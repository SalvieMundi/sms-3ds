// The bottom screen's map (#89): the stage's map from sdmc:/sms/maps/maps.pak (made on the first run,
// platform/3ds/mapprep), drawn under the HUD and following Mario, with a marker for him.
//
// The game thread reads the stage's map grid when the stage's archive is chosen (SMS3DS_MapStage, decomp
// patch 3ds-0076): a few KB, the blocks' hashes. Only the blocks on screen and a ring around it are in
// memory, in a fixed set of slots made at startup: the render thread asks for the ones it lacks and a
// loader thread reads them from the pack (a block not read yet shows the edge colour for a frame or two).
// The game's heap, nearly full during a stage's load, never holds a map's picture. The touch screen pans the map
// (the main thread's input, SMS3DS_MapTouch); it eases back to Mario a few seconds after the stylus lifts.
#include <3ds.h>
#include <citro3d.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>
#include "../platform/3ds/mapprep/mapprep.h"
#include "../platform/3ds/pica/pica_draw.h"

#include "../platform/3ds/texprep/texprep.h"

extern "C" int GX3DS_MapGoopTex(const void* map, const void* surf, uint32_t sfmt, uint32_t sw, uint32_t sh, void** surfTex,
                                void** mapTex, float* st, uint32_t* copied, int* chan);

namespace {

constexpr int kB = MAPPREP_BLOCK;                    // a block's side, pixels
constexpr uint32_t kEtcBytes = kB * kB / 2;          // an ETC1 block's bytes
constexpr float kScreenW = 320.f, kScreenH = 240.f;
// Where Mario sits on the screen: a little left of and below the middle, away from the HUD's counters
// (top) and FLUDD's tank (right); the red coins' row (bottom left) only shows while they are collected
constexpr float kMarioX = 140.f, kMarioY = 136.f;
constexpr float kMarkM = 10.f;
// (kMarkM: a marker drawn this far past the screen's edge, part of it showing)
constexpr uint64_t kPanBackMs = 3000, kPanEaseMs = 500;  // the pan kept after the stylus lifts, then eased away
// The map fades in once free play has begun and the blocks on screen are all read (or after kWaitMs, a
// block the loader could not read left out). It stays from then on (a pause, a save dialog, a cutscene
// keep it, Mario where he was), covered by the screen's own fade as the top screen is (SMS3DS_MapFade)
constexpr float kFadeMs = 1000.f;
constexpr uint64_t kWaitMs = 1500;

struct Layer {
	uint16_t w = 0, h = 0, nx = 0, ny = 0;
	float x0 = 0, z0 = 0, upp = 1;
	float yLo = -1e30f, yHi = 1e30f;  // Mario's heights it is shown for (layered stages)
	std::vector<uint64_t> grid;       // nx * ny: a block's hash, or MAPPREP_SOLID | RGB
	std::vector<uint64_t> water;      // nx * ny: its water mask's hash, or 0 (dry) / 1 (all water); empty: no water
	uint32_t edge = 0;                // 0xRRGGBB00: round a map smaller than the screen, its four corners' average
	// its movers (the pack's sheet, mapprep): each kind's sprite, drawn at the map's scale and unturned, and
	// where the scene places each mover; moverBase: its first in the stage's list (SMS3DS_MapMoverPlaces)
	struct Sprite {
		uint16_t x, y, w, h;
		float ox, oy;  // the object's origin in the sprite
		float top;     // its highest point over its origin (world units)
	};
	std::vector<uint8_t> moverSheet;  // RGBA8, rows top first
	uint16_t moverW = 0, moverH = 0;
	std::vector<Sprite> sprites;
	std::vector<int> moverSprite;
	std::vector<uint8_t> moverStatic;  // a canopy (the map's own pixels over a mover's path): drawn where placed, over all
	std::vector<int> moverUnder;  // its underside's sprite (a manhole, turned over in play: "<kind>~under"), or -1
	std::vector<int> moverOver;   // drawn untinted over it (an egg block's white: "<kind>~over"), or -1
	std::vector<float> moverXz;
	std::vector<std::string> moverModel;  // its model's name ("yoshiblock" of "yoshiblock@4^90,0"): the live one told by it
	int moverBase = 0;
	uint32_t serial = 0;  // (its own: the movers' texture follows it)
};
struct MapData {
	std::string scene;
	std::vector<Layer> layers;
	uint64_t retiredAt = 0;  // (the render thread's)
};

// The pack's index, read once (the game thread's)
FILE* s_pack;
bool s_packTried;
std::vector<MapprepMap> s_maps;
std::vector<MapprepBlock> s_blocks;  // sorted by hash

bool packOpen() {
	if (s_packTried) return s_pack != nullptr;
	s_packTried = true;
	s_pack = fopen("sdmc:/sms/maps/" MAPPREP_PACK_NAME, "rb");
	if (!s_pack) {
		fprintf(stderr, "[map] no map pack: the bottom screen shows the HUD alone\n");
		return false;
	}
	setvbuf(s_pack, nullptr, _IOFBF, 32 << 10);
	MapprepPackHeader hd;
	bool ok = fread(&hd, sizeof hd, 1, s_pack) == 1 && memcmp(hd.magic, "MAPP", 4) == 0 && hd.version == MAPPREP_PACK_VERSION;
	if (ok) {
		s_maps.resize(hd.maps), s_blocks.resize(hd.blocks);
		ok = fseek(s_pack, long(hd.mapsOffset), SEEK_SET) == 0 && fread(s_maps.data(), sizeof(MapprepMap), hd.maps, s_pack) == hd.maps &&
		     fseek(s_pack, long(hd.blocksOffset), SEEK_SET) == 0 && fread(s_blocks.data(), sizeof(MapprepBlock), hd.blocks, s_pack) == hd.blocks;
	}
	if (!ok) {
		fprintf(stderr, "[map] the map pack is unreadable or of another version\n");
		fclose(s_pack), s_pack = nullptr;
		s_maps.clear(), s_blocks.clear();
		return false;
	}
	std::sort(s_blocks.begin(), s_blocks.end(), [](const MapprepBlock& a, const MapprepBlock& b) { return a.hash < b.hash; });
	fprintf(stderr, "[map] map pack: %u maps, %u blocks\n", unsigned(s_maps.size()), unsigned(s_blocks.size()));
	return true;
}
const MapprepMap* findMap(const char* name) {
	for (const MapprepMap& m : s_maps)
		if (strncmp(m.name, name, sizeof m.name) == 0) return &m;
	return nullptr;
}
const MapprepBlock* findBlock(uint64_t hash) {
	auto it = std::lower_bound(s_blocks.begin(), s_blocks.end(), hash, [](const MapprepBlock& b, uint64_t h) { return b.hash < h; });
	return it != s_blocks.end() && it->hash == hash ? &*it : nullptr;
}

// One pixel of a map block (lx, ly from its top left), read from the pack: the 8 bytes of its 4x4 ETC1
// block (the texture's rows bottom up, 8x8 tiles of 2x2 blocks) and decoded
uint32_t blockPixel(uint64_t e, int lx, int ly) {
	if (e & MAPPREP_SOLID) return uint32_t(e) & 0xFFFFFF;
	const MapprepBlock* b = findBlock(e);
	const int X = lx, Y = MAPPREP_BLOCK - 1 - ly;
	const int k = ((Y / 8) * (MAPPREP_BLOCK / 8) + X / 8) * 4 + ((Y % 8) / 4) * 2 + (X % 8) / 4;
	uint64_t w = 0;
	if (!b || fseek(s_pack, long(b->offset + uint32_t(k) * 8), SEEK_SET) != 0 || fread(&w, 8, 1, s_pack) != 1) return 0;
	const uint32_t hi = uint32_t(w >> 32), lo = uint32_t(w);
	const int i = (X % 4) * 4 + (Y % 4), x = X % 4, y = Y % 4;
	const bool second = (hi & 1) ? y >= 2 : x >= 2;
	int c[3];
	for (int ch = 0; ch < 3; ch++) {
		const int sh = 27 - ch * 8;  // r, g, b at bits 27, 19, 11 (differential) / 28, 20, 12 and 24, 16, 8
		if (hi & 2) {
			const int base = int(hi >> sh) & 31, d = int(hi >> (sh - 3)) & 7;
			const int v = second ? (base + (d >= 4 ? d - 8 : d)) & 31 : base;
			c[ch] = (v << 3) | (v >> 2);
		} else
			c[ch] = int(hi >> (second ? sh - 3 : sh + 1) & 15) * 17;
	}
	static const int kT[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
	const int* t = kT[(hi >> (second ? 2 : 5)) & 7];
	const int idx = int((lo >> (16 + i)) & 1) << 1 | int((lo >> i) & 1);
	const int mod = idx == 0 ? t[0] : idx == 1 ? t[1] : idx == 2 ? -t[0] : -t[1];
	uint32_t rgb = 0;
	for (int ch = 0; ch < 3; ch++) rgb = rgb << 8 | uint32_t(std::min(255, std::max(0, c[ch] + mod)));
	return rgb;
}

// A map entry's own grid and blocks into d (sameMap followed)
bool loadLayer(const char* name, Layer& L) {
	const MapprepMap* m = findMap(name);
	// its water: its own (after its map entries), or sameWater's ("none": none)
	{
		const MapprepMap* w = m;
		for (int hops = 0; w && w->sameWater[0] && hops < 4; hops++) {
			char same[sizeof w->sameWater + 1] = {};
			memcpy(same, w->sameWater, sizeof w->sameWater);
			w = strcmp(same, "none") == 0 ? nullptr : findMap(same);
		}
		L.water.clear();
		if (w && w->grid) {
			L.water.resize(size_t(w->nx) * w->ny);
			if (fseek(s_pack, long(w->grid + uint32_t(L.water.size()) * 8), SEEK_SET) != 0 ||
			    fread(L.water.data(), 8, L.water.size(), s_pack) != L.water.size())
				L.water.clear();
		}
	}
	static uint32_t serial;
	L.serial = ++serial;
	auto movers = [&L](const MapprepMap* e) {
		if (!e->movers || !e->moversBytes || !L.sprites.empty()) return;
		const size_t sheet = size_t(e->moversW) * e->moversH * 4;
		std::vector<uint8_t> all(e->moversBytes);
		if (sheet > all.size() || fseek(s_pack, long(e->movers), SEEK_SET) != 0 || fread(all.data(), 1, all.size(), s_pack) != all.size()) return;
		const std::string text(all.begin() + long(sheet), all.end());
		std::vector<std::string> kinds;
		size_t at = 0;
		int birdBlocks = 0, windmillBlocks = 0, bridgeBoards = 0;
		while (at < text.size()) {
			size_t end = text.find('\n', at);
			if (end == std::string::npos) end = text.size();
			const std::string ln = text.substr(at, end - at);
			at = end + 1;
			char kind[64];
			int x, y, w, h;
			float a, b, c, top = 0;
			if (sscanf(ln.c_str(), "sprite %63s %d %d %d %d %f %f %f", kind, &x, &y, &w, &h, &a, &b, &top) >= 7) {
				kinds.push_back(kind);
				L.sprites.push_back({uint16_t(x), uint16_t(y), uint16_t(w), uint16_t(h), a, b, top});
			} else if (sscanf(ln.c_str(), "placed %63s %f %f %f", kind, &a, &b, &c) == 4) {
				// parts a mover makes for itself start nowhere near where the pack puts them (the Sand Bird's
				// body blocks; the big windmill's platforms): matched by their order instead (the game makes
				// them in order, the pack lists them so), told by an x of NaN; z: the group's number x 1000
				// plus the part's (decomp patch 3ds-0079 names the groups)
				// (a NaN x from the pack: its group and number given there, as the turning fences' on every level)
				if (a != a) {}
				else if (strcmp(kind, "sandbirdblock") == 0) a = NAN, b = float(birdBlocks++);
				else if (strcmp(kind, "bigwindmillblock") == 0) a = NAN, b = float(1000 + windmillBlocks++);
				else if (strcmp(kind, "hangingbridgeboard") == 0) a = NAN, b = float(2000 + bridgeBoards++);
				for (size_t k = 0; k < kinds.size(); k++)
					if (kinds[k] == kind) {
						L.moverSprite.push_back(int(k)), L.moverXz.push_back(a), L.moverXz.push_back(b);
						int under = -1;
						// (its other sprite: a manhole's underside, or the block a Boo is juiced into)
						const std::string uk = std::string(kind) + "~under", bk = std::string(kind) + "~block";
						for (size_t u = 0; u < kinds.size(); u++)
							if (kinds[u] == uk || kinds[u] == bk) under = int(u);
						L.moverUnder.push_back(under);
						int over = -1;
						const std::string ok = std::string(kind) + "~over";
						for (size_t u = 0; u < kinds.size(); u++)
							if (kinds[u] == ok) over = int(u);
						L.moverOver.push_back(over);
						L.moverStatic.push_back(strncmp(kind, "canopy", 6) == 0);
						L.moverModel.push_back(std::string(kind).substr(0, strcspn(kind, "@^~")));
						break;
					}
			}
		}
		all.resize(sheet);
		L.moverSheet.swap(all), L.moverW = e->moversW, L.moverH = e->moversH;
	};
	if (m) movers(m);
	for (int hops = 0; m && m->sameMap[0] && hops < 4; hops++) {
		char same[sizeof m->sameMap + 1] = {};
		memcpy(same, m->sameMap, sizeof m->sameMap);
		m = findMap(same);
		if (m) movers(m);
	}
	if (!m || !m->grid) return false;
	L.w = m->w, L.h = m->h, L.nx = m->nx, L.ny = m->ny, L.x0 = m->x0, L.z0 = m->z0, L.upp = m->unitsPerPixel;
	L.grid.resize(size_t(L.nx) * L.ny);
	if (L.water.size() != L.grid.size()) L.water.clear();  // (a water grid of another size: none)
	if (fseek(s_pack, long(m->grid), SEEK_SET) != 0 || fread(L.grid.data(), 8, L.grid.size(), s_pack) != L.grid.size()) return false;
	int sum[3] = {};
	for (int c = 0; c < 4; c++) {
		const int px = (c & 1) ? L.w - 1 : 0, py = (c & 2) ? L.h - 1 : 0;
		const uint32_t rgb = blockPixel(L.grid[size_t(py / MAPPREP_BLOCK) * L.nx + px / MAPPREP_BLOCK], px % MAPPREP_BLOCK, py % MAPPREP_BLOCK);
		for (int ch = 0; ch < 3; ch++) sum[ch] += int(rgb >> (16 - ch * 8)) & 255;
	}
	L.edge = uint32_t(sum[0] / 4) << 24 | uint32_t(sum[1] / 4) << 16 | uint32_t(sum[2] / 4) << 8;
	return true;
}

// Handed from the game thread to the render thread (kNone: the stage has no map)
MapData* const kNone = reinterpret_cast<MapData*>(uintptr_t(1));
std::atomic<MapData*> s_pending{nullptr};
bool s_haveMap;  // (the game thread's: the stage it loaded has a map)
// The render thread's
MapData* s_shown;
std::vector<MapData*> s_retired;

// Mario, from the game thread each frame of free play (torn reads only misplace the marker for a frame).
// Outside it (a stage's opening, a cutscene) the map is not drawn: the bottom screen is as it was without one.
volatile float s_marioX, s_marioY, s_marioZ;
volatile int s_marioDeg;
volatile uint64_t s_marioAt;  // osGetTime of the last update
volatile uint64_t s_earlyAt;  // (SMS3DS_MapEarly: his place known in the stage's opening)
volatile bool s_live;         // free play has begun in this stage (its opening shows no map)
volatile uint32_t s_fadeRgb;  // the screen's fade: its colour, and how far it covers (0 to 255)
volatile int s_fadeCover;
volatile uint32_t s_appFade;  // the application's fader: its colour, bit 24 while it goes out
volatile bool s_movieStop;    // a full-screen movie began (SMS3DS_MapMovie): no map until the stage runs again
float s_appCover;             // (render thread) the map's own fade toward it, 0 to 255
uint64_t s_appAt;
constexpr float kAppFadeMs = 333.f;  // its own cover jumps, so the map fades over this
volatile int s_layer;         // the layer he stands in
// (by the user's eye) Pianta Village's hanging bridge to the main island dips under the village level's cut:
// while he is on it the level shown stays as it was (the bridge's ends, THangingBridge::loadAfter, with a margin)
bool s_bridgeHold;
// The shines out in the stage, from the game thread each frame of free play (a torn read misplaces
// a marker for a frame); prepare copies them for the paint
// The marked objects (decomp patch 3ds-0079), as the game thread last gave them: places and kinds
// The movers where they are now (the game thread's, SMS3DS_MapMoversLive): 7 each, x y z, yaw in degrees
// (-1000: not shown), tint (0xRRGGBB in the float's bits) and size against the placed one along its own x, then
// its own z, in the stage's
// list's order (its layers' movers one after another)
constexpr int kMoverF = 7;  // x, y, z, yaw, tint, size across (its x), size down (its z)
constexpr int kMoversMax = 256;  // (Pianta Village lists 135: its turning fences on both levels)
volatile float s_moverLive[kMoverF * kMoversMax];
volatile int s_moverN;
// The render thread's: the sheet of the layer whose movers were last drawn, as a texture
C3D_Tex s_moverTex;
uint32_t s_moverTexFor;  // its layer's serial (0: none)
bool s_moverTexOk;
constexpr int kSpotsMax = 256;
volatile float s_spotXyz[3 * kSpotsMax];
volatile uint8_t s_spotKind[kSpotsMax];
volatile int s_spotN;
// The pan, from the main thread (screen pixels)
volatile float s_panX, s_panY;
volatile uint64_t s_panLift;  // when the stylus lifted (0: still down, or no pan)

void freeMap(MapData* d) { delete d; }

// The block slots: the screen spans at most 6 x 5 blocks, 10 x 9 with a ring of two around it, and a
// layered stage's other level where Mario stands is read ahead as well (Pianta Village: both at once);
// the rest keep blocks seen lately for panning back. Linear memory, made once at startup (kSlots * 2 KB).
constexpr int kSlots = 192;
constexpr int kWSlots = 96;                          // the water masks' (32 x 32 of 4-bit grey: 512 bytes)
constexpr uint32_t kWaterBytes = (kB / 2) * (kB / 2) / 2;
constexpr int kRing = kSlots + kWSlots + 1;
constexpr int kPad = 2;  // blocks read ahead around the screen
enum : int { kFree, kLoading, kReady };
struct Slot {
	C3D_Tex tex;
	uint64_t hash = 0;
	uint32_t usedFrame = 0;     // (the render thread's)
	std::atomic<int> state{kFree};
};
Slot* s_slots;
int s_slotCount;
Slot* s_wslots;  // (requests for them: kSlots + their index)
int s_wslotCount;
uint32_t s_frame;  // the render thread's frame count

// Requests, render thread -> loader thread (one each way: a ring of slot numbers, the offset in the slot)
uint32_t s_reqOffset[kSlots + kWSlots];
int s_ring[kRing];
std::atomic<uint32_t> s_head{0}, s_tail{0};
LightEvent s_wake;
bool s_asked;  // (the render thread's: a request queued this frame, the loader woken at its end)

// The loader: what is queued taken at once and read in the pack's order, neighbouring blocks in one read
// (a map's blocks were written in its order: the ones on screen together mostly lie side by side). Above
// the threads beside it in priority: it waits on the SD card nearly all the time, and a block waiting for
// the main thread's frame to end before its read is what showed the map tiling in.
constexpr int kRunMax = 16;
// A water mask (32 x 32 of 4-bit grey, rows top first) into the PICA's 4-bit texture: 8x8 tiles, Morton
// order, the even texel in the low nibble
void waterToTex(const uint8_t* m, C3D_Tex& tex) {
	uint8_t* dst = static_cast<uint8_t*>(tex.data);
	memset(dst, 0, kWaterBytes);
	constexpr int S = kB / 2;
	for (int y = 0; y < S; y++)
		for (int x = 0; x < S; x++) {
			const uint32_t v = (m[(size_t(y) * S + size_t(x)) / 2] >> ((x & 1) * 4)) & 15u;
			uint32_t mo = 0;
			for (int b = 0; b < 3; b++) mo |= ((uint32_t(x) >> b) & 1u) << (2 * b) | ((uint32_t(y) >> b) & 1u) << (2 * b + 1);
			const size_t ti = (size_t(y >> 3) * (S >> 3) + size_t(x >> 3)) * 64 + mo;
			dst[ti / 2] |= uint8_t(v << ((ti & 1) * 4));
		}
	C3D_TexFlush(&tex);
}
}  // namespace
// The loader's own reads (their part of SMS3DS_IoTicks/Bytes): the long_frame_ms lines (#83, #250)
extern "C" {
volatile uint64_t SMS3DS_MapIoTicks, SMS3DS_MapIoBytes;
}
namespace {
void mapIo(uint64_t t0, uint32_t bytes) {
	__atomic_add_fetch(&SMS3DS_MapIoTicks, svcGetSystemTick() - t0, __ATOMIC_RELAXED);
	__atomic_add_fetch(&SMS3DS_MapIoBytes, uint64_t(bytes), __ATOMIC_RELAXED);
}
void loaderMain(void*) {
	FILE* f = fopen("sdmc:/sms/maps/" MAPPREP_PACK_NAME, "rb");
	if (f) setvbuf(f, nullptr, _IONBF, 0);
	uint8_t* run = static_cast<uint8_t*>(malloc(kRunMax * kEtcBytes));
	int take[kSlots + kWSlots];
	uint32_t blocks = 0, reads = 0;
	uint64_t busy = 0;
	for (;;) {
		LightEvent_Wait(&s_wake);
		for (;;) {
			const uint32_t t0 = s_tail.load(), h = s_head.load();
			if (t0 == h) break;
			int n = 0;
			int nw = 0, wtake[kWSlots];
			for (uint32_t t = t0; t != h; t++) {
				const int r = s_ring[t % kRing];
				if (r >= kSlots) wtake[nw++] = r - kSlots;
				else take[n++] = r;
			}
			// the water masks: each read on its own, into the PICA's 4-bit texture (8x8 tiles, Morton order,
			// the even texel in the low nibble), rows top first
			for (int i = 0; i < nw; i++) {
				Slot& sl = s_wslots[wtake[i]];
				uint8_t m[kWaterBytes];
				const uint64_t t0 = svcGetSystemTick();
				const bool ok = f && fseek(f, long(s_reqOffset[kSlots + wtake[i]]), SEEK_SET) == 0 && fread(m, kWaterBytes, 1, f) == 1;
				mapIo(t0, kWaterBytes);
				if (ok) waterToTex(m, sl.tex);
				else
					sl.hash = 0;
				sl.state.store(ok ? kReady : kFree);
			}
			std::sort(take, take + n, [](int x, int y) { return s_reqOffset[x] < s_reqOffset[y]; });
			const uint64_t start = osGetTime();
			for (int i = 0; i < n;) {
				int k = 1;
				while (i + k < n && k < kRunMax && s_reqOffset[take[i + k]] == s_reqOffset[take[i]] + uint32_t(k) * kEtcBytes) k++;
				const uint32_t off = s_reqOffset[take[i]];
				const uint64_t t0 = svcGetSystemTick();
				const bool ok = f && run && fseek(f, long(off), SEEK_SET) == 0 && fread(run, kEtcBytes, size_t(k), f) == size_t(k);
				mapIo(t0, kEtcBytes * uint32_t(k));
				reads++;
				for (int j = 0; j < k; j++) {
					Slot& sl = s_slots[take[i + j]];
					if (ok) memcpy(sl.tex.data, run + size_t(j) * kEtcBytes, kEtcBytes), C3D_TexFlush(&sl.tex);
					else sl.hash = 0;
					sl.state.store(ok ? kReady : kFree);
				}
				i += k;
			}
			blocks += uint32_t(n), busy += osGetTime() - start;
			s_tail.store(h);
			if (blocks >= 256) {
				fprintf(stderr, "[map] blocks read: %u in %u reads, %u ms\n", unsigned(blocks), unsigned(reads), unsigned(busy));
				blocks = reads = 0, busy = 0;
			}
		}
	}
}

// The blocks around where Mario starts, read with the stage (SMS3DS_MapEarly, the game thread) in a few
// reads, so the map's first screen does not read the SD card in free play's first frames beside the game's
// own reads (#250); the render thread takes from it and frees it once free play has run kPreKeepMs
struct Preload {
	std::vector<uint64_t> hash;  // sorted
	std::vector<uint32_t> at;    // each one's bytes in data
	std::vector<uint8_t> data;
};
std::atomic<Preload*> s_pre{nullptr};
const void* s_preFor;  // (the map it was read for)
constexpr uint64_t kPreKeepMs = 3000;
constexpr int kPrePad = 2;  // blocks around the first screen
volatile uint64_t s_liveAt;

// The render thread: the block's texture if it is in, else asks for it (null until it is read): a map
// block (water false: ETC1) or a water mask (true: 4-bit grey)
C3D_Tex* blockTex(uint64_t hash, bool draw, bool water = false) {
	Slot* const slots = water ? s_wslots : s_slots;
	const int count = water ? s_wslotCount : s_slotCount;
	int lru = -1;
	for (int i = 0; i < count; i++) {
		Slot& sl = slots[i];
		if (sl.hash == hash && sl.state.load() != kFree) {
			sl.usedFrame = s_frame;
			return sl.state.load() == kReady && draw ? &sl.tex : nullptr;
		}
		// a slot the GPU may still read (drawn in the last two frames) or being read into is kept
		if (sl.state.load() != kLoading && s_frame - sl.usedFrame > 2 && (lru < 0 || sl.usedFrame < slots[lru].usedFrame)) lru = i;
	}
	const MapprepBlock* b = lru >= 0 ? findBlock(hash) : nullptr;
	if (!b || b->kind != (water ? 1 : 0) || b->bytes != (water ? kWaterBytes : kEtcBytes)) return nullptr;
	if (const Preload* p = s_pre.load()) {  // read with the stage (#250): from memory, no request
		auto it = std::lower_bound(p->hash.begin(), p->hash.end(), hash);
		if (it != p->hash.end() && *it == hash) {
			Slot& sl = slots[lru];
			const uint8_t* src = p->data.data() + p->at[size_t(it - p->hash.begin())];
			if (water) waterToTex(src, sl.tex);
			else memcpy(sl.tex.data, src, kEtcBytes), C3D_TexFlush(&sl.tex);
			sl.hash = hash, sl.usedFrame = s_frame, sl.state.store(kReady);
			return draw ? &sl.tex : nullptr;
		}
	}
	if (s_head.load() - s_tail.load() >= uint32_t(kRing - 1)) return nullptr;
	Slot& sl = slots[lru];
	sl.hash = hash, sl.usedFrame = s_frame, sl.state.store(kLoading);
	const int req = water ? kSlots + lru : lru;
	s_reqOffset[req] = b->offset;
	const uint32_t h = s_head.load();
	s_ring[h % kRing] = req;
	s_head.store(h + 1);
	s_asked = true;
	return nullptr;
}

void quad(C3D_Tex* t, float x, float y, float w, float h, uint32_t rgba) {
	const float xy[12] = {x, y, x + w, y, x + w, y + h, x, y, x + w, y + h, x, y + h};
	// (the block's top row at v = 0: the pack's blocks are encoded from the map's rows top first, as mapprep
	// reads them back from the GPU's tiles)
	const float uv[12] = {0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
	pica_bottom_tris(t, xy, t ? uv : nullptr, 2, rgba);
}

// The markers' pictures: sdmc:/sms/etc1/markers.bin (texprepMarkers: made from the disc at start-up,
// main.cpp), one sheet in s_markTex, each kind's rectangle on it; read by SMS3DS_MapInit. Without it the
// shines are drawn stars and nothing else is marked.
C3D_Tex s_markTex;
bool s_markOk;
uint8_t s_markRect[TEXPREP_MARK_COUNT][4];

bool markersLoad() {
	FILE* f = fopen("sdmc:/sms/etc1/" TEXPREP_MARK_NAME, "rb");
	if (!f) return false;
	TexprepMarkHeader hd;
	constexpr int W = TEXPREP_MARK_SHEET_W, H = TEXPREP_MARK_SHEET_H;
	std::vector<uint8_t> px(size_t(W) * H * 4);
	const bool ok = fread(&hd, sizeof hd, 1, f) == 1 && memcmp(hd.magic, "MRKS", 4) == 0 && hd.version == TEXPREP_MARK_VERSION &&
	                hd.count == TEXPREP_MARK_COUNT && fread(px.data(), 1, px.size(), f) == px.size();
	fclose(f);
	if (!ok) return false;
	C3D_TexInitParams p{};
	p.width = W, p.height = H, p.maxLevel = 0, p.format = GPU_RGBA8, p.type = GPU_TEX_2D, p.onVram = false;
	if (!C3D_TexInitWithParams(&s_markTex, nullptr, p)) return false;
	C3D_TexSetFilter(&s_markTex, GPU_NEAREST, GPU_NEAREST);  // (drawn one texel to a pixel)
	C3D_TexSetWrap(&s_markTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	// into the PICA's 8x8 tiles, texels in Morton order, the sheet's top row first: v runs up the sheet
	// (v = 1 its top row), as the coordinates below say
	uint32_t* dst = (uint32_t*)s_markTex.data;
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			const uint8_t* c = &px[(size_t(y) * W + x) * 4];
			const int ty = y;
			uint32_t m = 0;
			for (int b = 0; b < 3; b++) m |= ((x >> b) & 1u) << (2 * b) | ((ty >> b) & 1u) << (2 * b + 1);
			dst[(size_t(ty >> 3) * (W >> 3) + size_t(x >> 3)) * 64 + m] = uint32_t(c[0]) << 24 | uint32_t(c[1]) << 16 | uint32_t(c[2]) << 8 | c[3];
		}
	C3D_TexFlush(&s_markTex);
	memcpy(s_markRect, hd.rect, sizeof s_markRect);
	return true;
}

// The goop (decomp patch 3ds-0080, SMS3DS_MapGoop): the stage's flat goop layers, handed over by the game
// thread each frame of play (SMS3DS_MapGoopSet). Drawn as the world draws them, from the renderer's own
// textures (GX3DS_MapGoopTex): the goop's surface for its colour, the goop map's copy for its alpha.
constexpr int kGoopMax = 16;
constexpr float kGoopTile = 160.f;  // the goop's surface repeats once every this many pixels of the map
struct GoopSrc {
	float x0, z0, texel;
	int lw, lh;
	const void* map;
	const void* surf;
	uint32_t sfmt, sw, sh;
	int threshold;  // the goop's strength from which it shows (the game's polluted threshold)
};
GoopSrc s_goopIn[kGoopMax];
std::atomic<int> s_goopN{0};
// Whether goop shows at (x, z) on the map: its byte there (the game's own map, TPollutionPos::mapIndex) at
// its layer's threshold
bool goopAt(float x, float z) {
	const int n = std::min(s_goopN.load(), kGoopMax);
	for (int i = 0; i < n; i++) {
		const GoopSrc& g = s_goopIn[i];
		if (!g.map || g.lw < 3) continue;
		const int tx = int(floorf((x - g.x0) / g.texel)), tz = int(floorf((z - g.z0) / g.texel));
		if (tx < 0 || tz < 0 || tx >= (1 << g.lw) || tz >= (1 << g.lh)) continue;
		// (#283: the map's native buffer, the PICA's 8x8 tiles in Morton order, rows from the bottom)
		const size_t ry = size_t((1 << g.lh) - 1 - tz), ux = size_t(tx);
		const size_t si = ((ry >> 3) * (size_t(1) << (g.lw - 3)) + (ux >> 3)) * 64 + ((ux & 1) | (ry & 1) << 1 | (ux & 2) << 1 |
		                                                                          (ry & 2) << 2 | (ux & 4) << 2 | (ry & 4) << 3);
		if (static_cast<const uint8_t*>(g.map)[si] >= g.threshold) return true;
	}
	return false;
}

// The water's patterns: sdmc:/sms/etc1/water.bin (texprepWater, made at start-up), white with the pattern
// in alpha, repeating; laid twice over the water (two layers crossing, scrolling), through its mask, each
// at kWaterAlpha of the map's strength. s_waterFull: the mask of a block that is water all over.
constexpr int kWaterPats = TEXPREP_WATER_COUNT;
constexpr uint32_t kWaterAlpha = 54;  // of 256 (3/8 read as too bright, 1/4 a little strong)
constexpr float kWaterTile = 96.f;  // the pattern repeats once every this many pixels of the map
C3D_Tex s_waterPat[kWaterPats];
bool s_waterPatOk;
C3D_Tex s_waterFull;

bool waterLoad() {
	FILE* f = fopen("sdmc:/sms/etc1/" TEXPREP_WATER_NAME, "rb");
	if (!f) return false;
	TexprepWaterHeader hd;
	constexpr int S = TEXPREP_WATER_SIDE;
	std::vector<uint8_t> px(size_t(S) * S * 4 * kWaterPats);
	const bool ok = fread(&hd, sizeof hd, 1, f) == 1 && memcmp(hd.magic, "WTRS", 4) == 0 && hd.version == TEXPREP_WATER_VERSION &&
	                hd.count == kWaterPats && fread(px.data(), 1, px.size(), f) == px.size();
	fclose(f);
	if (!ok) return false;
	for (int k = 0; k < kWaterPats; k++) {
		C3D_TexInitParams p{};
		p.width = S, p.height = S, p.maxLevel = 0, p.format = GPU_RGBA8, p.type = GPU_TEX_2D, p.onVram = false;
		if (!C3D_TexInitWithParams(&s_waterPat[k], nullptr, p)) return false;
		C3D_TexSetFilter(&s_waterPat[k], GPU_LINEAR, GPU_LINEAR);
		C3D_TexSetWrap(&s_waterPat[k], GPU_REPEAT, GPU_REPEAT);
		uint32_t* dst = (uint32_t*)s_waterPat[k].data;
		const uint8_t* src = &px[size_t(k) * S * S * 4];
		for (int y = 0; y < S; y++)
			for (int x = 0; x < S; x++) {
				const uint8_t* c = &src[(size_t(y) * S + x) * 4];
				uint32_t m = 0;
				for (int b = 0; b < 3; b++) m |= ((uint32_t(x) >> b) & 1u) << (2 * b) | ((uint32_t(y) >> b) & 1u) << (2 * b + 1);
				dst[(size_t(y >> 3) * (S >> 3) + size_t(x >> 3)) * 64 + m] = uint32_t(c[0]) << 24 | uint32_t(c[1]) << 16 | uint32_t(c[2]) << 8 | c[3];
			}
		C3D_TexFlush(&s_waterPat[k]);
	}
	C3D_TexInitParams p{};
	p.width = 8, p.height = 8, p.maxLevel = 0, p.format = GPU_L4, p.type = GPU_TEX_2D, p.onVram = false;
	if (!C3D_TexInitWithParams(&s_waterFull, nullptr, p)) return false;
	memset(s_waterFull.data, 0xFF, 32);
	C3D_TexFlush(&s_waterFull);
	return true;
}

// The render thread's fade: the map's opacity, and when the blocks on screen were first wanted
float s_alpha;
uint64_t s_lastDraw, s_wantSince;
// A layered stage's change of level: the level shown stays until the one Mario is in has its blocks on
// screen (or kLayerWaitMs passed), then the two cross-fade over kCrossMs
constexpr uint64_t kLayerWaitMs = 1000;
constexpr float kCrossMs = 300.f;
int s_drawLayer = -1, s_fromLayer;
uint64_t s_crossAt, s_layerWantAt;

// Where a layer is seen from: its pixel at the screen's top left, Mario's pixel, the blocks on screen
struct View {
	float ox, oy, mx, my;
	int bx0, by0, bx1, by1;
	uint32_t edge;  // round a map smaller than the screen: its four corners' average (Layer::edge)
};
View viewOf(const Layer& L, float panX, float panY) {
	auto origin = [](float want, float size, float screen) {
		if (size <= screen) return floorf((size - screen) * 0.5f);  // a small map: in the middle
		return floorf(std::min(std::max(want, 0.f), size - screen));
	};
	View v;
	v.mx = (s_marioX - L.x0) / L.upp, v.my = (s_marioZ - L.z0) / L.upp;
	v.ox = origin(v.mx - kMarioX + panX, L.w, kScreenW), v.oy = origin(v.my - kMarioY + panY, L.h, kScreenH);
	v.bx0 = std::max(0, int(floorf(v.ox / kB))), v.by0 = std::max(0, int(floorf(v.oy / kB)));
	v.bx1 = std::min(int(L.nx) - 1, int(floorf((v.ox + kScreenW - 1) / kB)));
	v.by1 = std::min(int(L.ny) - 1, int(floorf((v.oy + kScreenH - 1) / kB)));
	v.edge = L.edge;
	return v;
}
// The blocks on screen asked for (returns how many are not in yet), then the ring of pad around it
int ask(const Layer& L, const View& v, int pad) {
	int missing = 0;
	for (int by = v.by0; by <= v.by1; by++)
		for (int bx = v.bx0; bx <= v.bx1; bx++) {
			const uint64_t e = L.grid[size_t(by) * L.nx + bx];
			if (!(e & MAPPREP_SOLID) && !blockTex(e, true)) missing++;
		}
	for (int by = std::max(0, v.by0 - pad); by <= std::min(int(L.ny) - 1, v.by1 + pad); by++)
		for (int bx = std::max(0, v.bx0 - pad); bx <= std::min(int(L.nx) - 1, v.bx1 + pad); bx++) {
			if (by >= v.by0 && by <= v.by1 && bx >= v.bx0 && bx <= v.bx1) continue;
			const uint64_t e = L.grid[size_t(by) * L.nx + bx];
			if (!(e & MAPPREP_SOLID)) blockTex(e, false);
		}
	return missing;
}
void paint(const Layer& L, const View& v, uint32_t a) {
	// the background only round the blocks drawn, and in a block not read in yet: under them it doubled up
	// while the map faded in (two layers at a third each cover more than a third), so a level crossing in
	// came in with its blocks ahead of the colour round them
	const float gx0 = float(v.bx0 * kB) - v.ox, gy0 = float(v.by0 * kB) - v.oy;
	const float gx1 = float((v.bx1 + 1) * kB) - v.ox, gy1 = float((v.by1 + 1) * kB) - v.oy;
	if (v.bx1 < v.bx0 || v.by1 < v.by0) {
		quad(nullptr, 0, 0, kScreenW, kScreenH, v.edge | a);
	} else {
		const float W = kScreenW, H = kScreenH;
		if (gy0 > 0) quad(nullptr, 0, 0, W, gy0, v.edge | a);
		if (gy1 < H) quad(nullptr, 0, gy1, W, H - gy1, v.edge | a);
		const float my0 = std::max(0.f, gy0), my1 = std::min(H, gy1);
		if (my1 > my0) {
			if (gx0 > 0) quad(nullptr, 0, my0, gx0, my1 - my0, v.edge | a);
			if (gx1 < W) quad(nullptr, gx1, my0, W - gx1, my1 - my0, v.edge | a);
		}
	}
	for (int by = v.by0; by <= v.by1; by++)
		for (int bx = v.bx0; bx <= v.bx1; bx++) {
			const uint64_t e = L.grid[size_t(by) * L.nx + bx];
			const float x = float(bx * kB) - v.ox, y = float(by * kB) - v.oy;
			if (e & MAPPREP_SOLID) quad(nullptr, x, y, kB, kB, uint32_t(e << 8) | a);
			else if (C3D_Tex* t = blockTex(e, true)) quad(t, x, y, kB, kB, 0xFFFFFF00u | a);
			else quad(nullptr, x, y, kB, kB, v.edge | a);
		}
}

// The render thread, each frame (pica_set_bottom_under): the map's state brought up to date (the
// stage's map, its layer, the blocks it asks for, its fades), what it will paint kept in s_ps, and
// whether that differs from the last frame's (1): unchanged, with the HUD unchanged too, the bottom
// screen is neither drawn nor handed over again.
struct PaintState {
	bool on;          // something to paint
	MapData* d;
	int drawLayer, fromLayer;
	float px, py, k;  // the pan; the crossfade (1: none)
	uint32_t a;       // the map's alpha, 0 to 255
	uint32_t fade;    // the fade over it: 0xRRGGBBAA (A 0: none)
	uint32_t tint[4]; // the game's tints over its picture (TSunGlass, decomp patch 3ds-0085): 0xRRGGBBAA
	int nTint;
	// Delfino Plaza's Shine shadow (SMS3DS_MapEclipse): its lit circle at Mario's height, in world units
	// (r < 0: Mario's height is outside the dome, all of it shadowed), and its colour 0xRRGGBBAA (A 0: none)
	float eclX, eclZ, eclR;
	uint32_t eclRgba;
	int waterPat;     // the water's pattern (-1: none)
	uint64_t waterMs; // its time (its scroll)
	// each map's own stack over its blocks, [0] the one faded from, [1] the one shown: its goop (a
	// texture each, its place on the screen, its colour) and its markers (places on the screen and kinds)
	struct Stack {
		int nGoop;
		void* goopSurf[kGoopMax];
		void* goopMap[kGoopMax];
		float goopXy[kGoopMax][4];  // its place on the screen
		float goopSt[kGoopMax][4];  // where the copy lies in its texture (GX3DS_MapGoopTex)
		int goopThreshold[kGoopMax];
		int goopChan[kGoopMax];  // the channel its map's copy keeps it in (goop_pack: Ricco Harbor's two share one)
		int nSpot;
		float spot[2 * kSpotsMax];
		uint8_t spotKind[kSpotsMax];
		int nMover;
		float mover[3 * kMoversMax];  // its origin on the screen, and its yaw (radians)
		float moverScale[2 * kMoversMax];  // its size against its sprite's, along its own x and z (a stretched block)
		int moverSprite[kMoversMax];
		uint32_t moverTint[kMoversMax];  // 0xRRGGBB00
		float moverY[kMoversMax];        // its top's height: drawn lowest first, so a higher one passes over (a
		                                 // platform under a tree's crown, a pepper on a platform)
	} st[2];
};
PaintState s_ps;
// TSunGlass's tints (SMS3DS_MapTint), each object's latest; kept until the stage changes. Additive ones
// (that brighten the picture) are not drawn: the map's draws only blend by alpha.
struct Tint {
	const void* who;
	uint32_t rgba;
};
Tint s_tint[4];
int s_nTint;
bool s_tintAddSeen;
// SMS3DS_MapEclipse's latest, and when (the shadow leaves the map a moment after the game stops drawing it)
volatile float s_eclX, s_eclY, s_eclZ, s_eclR;
volatile uint32_t s_eclRgba;
volatile uint64_t s_eclAt;
// the lit circle's mask: alpha 0 inside, 255 outside, over a couple of texels at its edge
C3D_Tex s_eclTex;
int s_eclTexOk;  // 0 not tried, 1 made, -1 no room
constexpr int kEclTex = 64;
bool eclipseTex() {
	if (s_eclTexOk) return s_eclTexOk > 0;
	s_eclTexOk = -1;
	C3D_TexInitParams p{};
	p.width = kEclTex, p.height = kEclTex, p.maxLevel = 0, p.format = GPU_RGBA8, p.type = GPU_TEX_2D, p.onVram = false;
	if (!C3D_TexInitWithParams(&s_eclTex, nullptr, p)) return false;
	C3D_TexSetFilter(&s_eclTex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(&s_eclTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	uint32_t* dst = (uint32_t*)s_eclTex.data;
	constexpr float c = kEclTex * 0.5f, edge = 1.5f;  // (texels: the circle's rim fades over about 3)
	for (int y = 0; y < kEclTex; y++)
		for (int x = 0; x < kEclTex; x++) {
			const float d = sqrtf((x + 0.5f - c) * (x + 0.5f - c) + (y + 0.5f - c) * (y + 0.5f - c)) - (c - edge - 0.5f);
			const float a = std::max(0.f, std::min(1.f, (d + edge) / (2.f * edge)));
			uint32_t m = 0;
			for (int b = 0; b < 3; b++) m |= ((x >> b) & 1u) << (2 * b) | ((y >> b) & 1u) << (2 * b + 1);
			dst[(size_t(y >> 3) * (kEclTex >> 3) + size_t(x >> 3)) * 64 + m] = 0xFFFFFF00u | uint32_t(a * 255.f + 0.5f);
		}
	C3D_TexFlush(&s_eclTex);
	s_eclTexOk = 1;
	return true;
}
int32_t s_sig[18];
int prepare() {
	s_ps.on = false;
	if (MapData* p = s_pending.exchange(nullptr)) {
		if (s_shown) s_shown->retiredAt = osGetTime(), s_retired.push_back(s_shown);
		s_shown = p == kNone ? nullptr : p;
		s_alpha = 0, s_wantSince = 0;  // a new stage's map: hidden until its blocks are in
		s_drawLayer = -1, s_crossAt = s_layerWantAt = 0;
		s_appCover = 0;
	}
	const uint64_t now = osGetTime();
	for (size_t i = 0; i < s_retired.size();)
		if (now - s_retired[i]->retiredAt > 500) freeMap(s_retired[i]), s_retired.erase(s_retired.begin() + long(i));
		else i++;
	MapData* d = s_shown;
	const float dt = s_lastDraw ? float(std::min<uint64_t>(now - s_lastDraw, 100)) : 0.f;
	s_lastDraw = now;
	auto changed = [](const int32_t* sig) {
		const bool c = memcmp(sig, s_sig, sizeof s_sig) != 0;
		memcpy(s_sig, sig, sizeof s_sig);
		return c ? 1 : 0;
	};
	const int32_t none[18] = {};
	if (!d || d->layers.empty() || !s_slotCount) return changed(none);
	if (!s_live) return changed(none);  // (the stage's opening)
	if (s_pre.load() && (d != s_preFor || now - s_liveAt > kPreKeepMs)) delete s_pre.exchange(nullptr);
	s_frame++;
	s_asked = false;
	float pan = 1.f;
	if (const uint64_t lift = s_panLift; lift && now > lift + kPanBackMs)
		pan = now >= lift + kPanBackMs + kPanEaseMs ? 0.f : 1.f - float(now - lift - kPanBackMs) / kPanEaseMs;
	const float px = s_panX * pan, py = s_panY * pan;
	const int nl = int(d->layers.size());
	const int want = s_layer >= 0 && s_layer < nl ? s_layer : 0;
	if (s_drawLayer < 0 || s_drawLayer >= nl) s_drawLayer = want;
	// the level shown first (its blocks are the screen's), then the one he is in, then any other his
	// place lies in (read ahead: the level under or over him is in before he gets there)
	const Layer& L = d->layers[size_t(s_drawLayer)];
	const View v = viewOf(L, px, py);
	const int missing = ask(L, v, kPad);
	if (want != s_drawLayer && !s_crossAt) {
		const Layer& W = d->layers[size_t(want)];
		const int wantMissing = ask(W, viewOf(W, px, py), kPad);
		if (!s_layerWantAt) s_layerWantAt = now;
		if (!wantMissing || now - s_layerWantAt > kLayerWaitMs) s_fromLayer = s_drawLayer, s_drawLayer = want, s_crossAt = now, s_layerWantAt = 0;
	} else if (want == s_drawLayer) {
		s_layerWantAt = 0;
	}
	for (int i = 0; i < nl; i++) {
		const Layer& O = d->layers[size_t(i)];
		if (i == s_drawLayer || i == want || s_marioX < O.x0 || s_marioX > O.x0 + O.w * O.upp || s_marioZ < O.z0 || s_marioZ > O.z0 + O.h * O.upp) continue;
		ask(O, viewOf(O, px, py), kPad);
	}
	if (s_asked) LightEvent_Signal(&s_wake);
	if (!s_wantSince) s_wantSince = now;
	if (s_alpha > 0 || !missing || now - s_wantSince > kWaitMs) s_alpha = std::min(1.f, s_alpha + std::max(dt, 1.f) / kFadeMs);
	// From a full-screen movie until the stage runs again (its loads between movies included) the map is
	// not drawn, so the bottom screen is black: the stage's fade is not sent then, and its last one (the
	// white after a shine) would have stayed over the map (#239).
	if (s_movieStop) return changed(none);
	if (s_alpha <= 0) return changed(none);
	const uint32_t a = uint32_t(s_alpha * 255.f + 0.5f);
	// a change of level: the old one under the new, which comes in over it
	float k = 1.f;
	if (s_crossAt) {
		k = float(now - s_crossAt) / kCrossMs;
		if (k >= 1.f) k = 1.f, s_crossAt = 0;
	}
	// the screen's fade over it, as over the top screen (the HUD stays over both)
	// (the application's fader, leaving an area or a wipe, covers at once: the map takes its colour
	// and goes there over a third of a second; the shine get's fade is followed as it goes)
	uint32_t fade = 0;
	{
		const uint64_t t = osGetTime();
		const float step = s_appAt ? float(std::min<uint64_t>(t - s_appAt, 100)) * 255.f / kAppFadeMs : 0.f;
		s_appAt = t;
		const uint32_t app = s_appFade;
		s_appCover = (app >> 24) ? std::min(255.f, s_appCover + step) : std::max(0.f, s_appCover - step);
		const int appCover = int(s_appCover), cover = std::min(int(s_fadeCover), 255);
		if (appCover > cover) fade = ((app & 0xFFFFFF) << 8) | uint32_t(appCover);
		else if (cover > 0) fade = (s_fadeRgb << 8) | uint32_t(cover);
	}
	s_ps.on = true, s_ps.d = d, s_ps.drawLayer = s_drawLayer, s_ps.fromLayer = s_fromLayer;
	s_ps.px = px, s_ps.py = py, s_ps.k = k, s_ps.a = a, s_ps.fade = fade;
	s_ps.nTint = 0;
	for (int i = 0; i < s_nTint; i++)
		if (s_tint[i].rgba & 0xFF) s_ps.tint[s_ps.nTint++] = s_tint[i].rgba;
	s_ps.eclRgba = 0;
	// (signed: the game thread may stamp it after this frame's clock was read)
	if (const uint64_t at = s_eclAt; at && int64_t(now - at) < 500 && (s_eclRgba & 0xFF)) {
		const float dy = s_marioY - s_eclY, r2 = s_eclR * s_eclR - dy * dy;
		s_ps.eclX = s_eclX, s_ps.eclZ = s_eclZ, s_ps.eclR = r2 > 0.f ? sqrtf(r2) : -1.f, s_ps.eclRgba = s_eclRgba;
	}
	s_ps.waterMs = now, s_ps.waterPat = s_waterPatOk ? 0 : -1;
	bool anyWater = false;
	s_ps.st[0].nGoop = s_ps.st[0].nSpot = s_ps.st[1].nGoop = s_ps.st[1].nSpot = 0;
	const View dv = viewOf(d->layers[size_t(s_drawLayer)], px, py);
	const View fv = k < 1.f ? viewOf(d->layers[size_t(s_fromLayer)], px, py) : View{};
	// each map's stack: [1] the level shown, and [0] the one faded from while the two cross (kept up to date
	// only then: it is drawn only then)
	int32_t shineSig = 0;
	uint32_t goopSig = 0;  // the goop maps' latest copies (a new one: the screen drawn again)
	for (int si = k < 1.f ? 0 : 1; si < 2; si++) {
		const int li = si ? s_drawLayer : s_fromLayer;
		const Layer& L = d->layers[size_t(li)];
		const View& v = si ? dv : fv;
		PaintState::Stack& S = s_ps.st[si];
		// the goop over its ground (on screen): on a stage's first level only (by the user's eye: Pianta Village's
		// lower level never shows goop; Plaza's rooms and the hotel's floors have none)
		const int ng = li == 0 ? std::min(s_goopN.load(), kGoopMax) : 0;
		for (int i = 0; i < ng; i++) {
			const GoopSrc& g = s_goopIn[i];
			const float x0 = (g.x0 - L.x0) / L.upp - v.ox, y0 = (g.z0 - L.z0) / L.upp - v.oy;
			const float x1 = x0 + float(1 << g.lw) * g.texel / L.upp, y1 = y0 + float(1 << g.lh) * g.texel / L.upp;
			if (x1 < 0 || y1 < 0 || x0 > kScreenW || y0 > kScreenH) continue;
			if (!g.surf) continue;
			uint32_t copied = 0;
			if (!GX3DS_MapGoopTex(g.map, g.surf, g.sfmt, g.sw, g.sh, &S.goopSurf[S.nGoop], &S.goopMap[S.nGoop], S.goopSt[S.nGoop], &copied, &S.goopChan[S.nGoop])) continue;
			goopSig = goopSig * 31u + copied;
			S.goopThreshold[S.nGoop] = g.threshold;
			S.goopXy[S.nGoop][0] = x0, S.goopXy[S.nGoop][1] = y0, S.goopXy[S.nGoop][2] = x1, S.goopXy[S.nGoop][3] = y1;
			S.nGoop++;
		}
		// its water on screen: the masks asked for (read ahead as the map's blocks are not: they are small)
		if (s_waterPatOk && !L.water.empty())
			for (int by = v.by0; by <= v.by1; by++)
				for (int bx = v.bx0; bx <= v.bx1; bx++) {
					const uint64_t e = L.water[size_t(by) * L.nx + bx];
					if (e) anyWater = true;
					if (e > 1) blockTex(e, false, true);
				}
		// the marked objects on this level's map and on the screen (with a marker's margin), where they show
		const int n = std::min(int(s_spotN), kSpotsMax);
		uint32_t h = 2166136261u ^ uint32_t(si);
		for (int i = 0; i < n; i++) {
			const float x = s_spotXyz[3 * i], y = s_spotXyz[3 * i + 1], z = s_spotXyz[3 * i + 2];
			const uint8_t kind = s_spotKind[i] & 0x1F;
			if (kind >= TEXPREP_MARK_COUNT || (!s_markOk && kind != TEXPREP_MARK_SHINE)) continue;
			if (y < L.yLo || y >= L.yHi) continue;  // (another level's)
			const float sx = (x - L.x0) / L.upp - v.ox, sy = (z - L.z0) / L.upp - v.oy;
			if (sx < -kMarkM || sy < -kMarkM || sx > kScreenW + kMarkM || sy > kScreenH + kMarkM) continue;
			// drawn on goop: as one covered (the goop maps are often pictures, the markers over them faint)
			const uint8_t sk = (s_spotKind[i] & 0xC0) || li != 0 || !goopAt(x, z) ? s_spotKind[i] : uint8_t(s_spotKind[i] | 0x80);
			S.spot[2 * S.nSpot] = floorf(sx), S.spot[2 * S.nSpot + 1] = floorf(sy), S.spotKind[S.nSpot] = sk;
			h = (h ^ uint32_t(int32_t(sx))) * 16777619u, h = (h ^ uint32_t(int32_t(sy))) * 16777619u, h = (h ^ sk) * 16777619u;
			S.nSpot++;
		}
		shineSig ^= int32_t(h ^ uint32_t(S.nSpot));
		// its movers on the screen (with their sprite's reach), where they are now
		S.nMover = 0;
		const int nm = std::min(int(s_moverN), kMoversMax);
		uint32_t hm = 2166136261u ^ uint32_t(si + 7);
		for (size_t i = 0; i < L.moverSprite.size(); i++) {
			const int g = L.moverBase + int(i);
			if (g >= nm) break;
			const bool fixed = i < L.moverStatic.size() && L.moverStatic[i];
			const float yaw = fixed ? 0.f : s_moverLive[kMoverF * g + 3];
			if (yaw <= -999.f) continue;
			float x = s_moverLive[kMoverF * g], y = s_moverLive[kMoverF * g + 1], z = s_moverLive[kMoverF * g + 2];
			uint32_t tint = 0xFFFFFF;
			if (fixed) x = L.moverXz[2 * i], z = L.moverXz[2 * i + 1], y = std::max(L.yLo, std::min(L.yHi - 1.f, 0.f));
			else {
				const float t = s_moverLive[kMoverF * g + 4];
				memcpy(&tint, &t, 4);
			}
			if (y < L.yLo || y >= L.yHi) continue;
			// turned over (a manhole; decomp patch 3ds-0079 sets the tint's bit 24): its underside's sprite
			const int spi = (tint & 0x1000000u) && i < L.moverUnder.size() && L.moverUnder[i] >= 0 ? L.moverUnder[i] : L.moverSprite[i];
			const Layer::Sprite& sp = L.sprites[size_t(spi)];
			const float reach = float(sp.w + sp.h) * 4.f;
			const float sx = (x - L.x0) / L.upp - v.ox, sy = (z - L.z0) / L.upp - v.oy;
			if (sx < -reach || sy < -reach || sx > kScreenW + reach || sy > kScreenH + reach) continue;
			S.mover[3 * S.nMover] = sx, S.mover[3 * S.nMover + 1] = sy, S.mover[3 * S.nMover + 2] = yaw * float(M_PI / 180.0);
			S.moverSprite[S.nMover] = spi;
			S.moverTint[S.nMover] = (tint & 0xFFFFFF) << 8;
			const float scale = fixed ? 1.f : std::max(0.f, std::min(4.f, float(s_moverLive[kMoverF * g + 5])));
			const float scaleZ = fixed ? 1.f : std::max(0.f, std::min(4.f, float(s_moverLive[kMoverF * g + 6])));
			S.moverScale[2 * S.nMover] = scale, S.moverScale[2 * S.nMover + 1] = scaleZ;
			hm = (hm ^ uint32_t(int32_t(scale * 64.f))) * 16777619u;
			hm = (hm ^ uint32_t(int32_t(scaleZ * 64.f))) * 16777619u;
			S.moverY[S.nMover] = y + sp.top * scale;
			hm = (hm ^ tint) * 16777619u;
			hm = (hm ^ uint32_t(int32_t(sx * 2.f))) * 16777619u, hm = (hm ^ uint32_t(int32_t(sy * 2.f))) * 16777619u;
			hm = (hm ^ uint32_t(int32_t(yaw * 4.f))) * 16777619u;
			S.nMover++;
			// (an egg block: its white parts over its tinted sprite, untinted, sorted just above it)
			if (i < L.moverOver.size() && L.moverOver[i] >= 0 && S.nMover < kMoversMax) {
				const int o = S.nMover - 1;
				memcpy(&S.mover[3 * S.nMover], &S.mover[3 * o], 3 * sizeof(float));
				S.moverSprite[S.nMover] = L.moverOver[i];
				S.moverTint[S.nMover] = 0xFFFFFFu << 8;
				S.moverScale[2 * S.nMover] = S.moverScale[2 * o], S.moverScale[2 * S.nMover + 1] = S.moverScale[2 * o + 1];
				S.moverY[S.nMover] = S.moverY[o] + 0.01f;
				S.nMover++;
			}
		}
		shineSig ^= int32_t(hm ^ uint32_t(S.nMover << 8));
	}
	if (s_asked) LightEvent_Signal(&s_wake), s_asked = false;  // (the water masks asked for above)
	const int32_t sig[18] = {1, int32_t(uintptr_t(d)), s_drawLayer, k < 1.f ? s_fromLayer : -1, int32_t(dv.ox), int32_t(dv.oy),
	                         int32_t(fv.ox), int32_t(fv.oy), int32_t(floorf((dv.mx - dv.ox) * 2.f)), int32_t(floorf((dv.my - dv.oy) * 2.f)),
	                         s_marioDeg, int32_t(a), int32_t(float(a) * k + 0.5f), int32_t(fade), missing, int32_t(dv.edge), shineSig, int32_t(goopSig ^ (anyWater ? uint32_t(now) : 0u))};
	return changed(sig);
}

// The render thread, when the bottom screen is drawn: what prepare kept, painted
void paintNow() {
	if (!s_ps.on) return;
	MapData* const d = s_ps.d;
	const float px = s_ps.px, py = s_ps.py, k = s_ps.k;
	const uint32_t a = s_ps.a;
	const Layer& D = d->layers[size_t(s_ps.drawLayer)];
	const View dv = viewOf(D, px, py);
	// a map's stack: its blocks, its goop, its markers (shines last, on top: each its picture one texel to a
	// pixel, or without the sheet a shine's drawn star, dark under yellow)
	auto stack = [&](int si, const Layer& L, const View& v, uint32_t sa) {
		paint(L, v, sa);
		const PaintState::Stack& S = s_ps.st[si];
		for (int i = 0; i < S.nGoop; i++) {
			const float* r = S.goopXy[i];
			const float* m = S.goopSt[i];
			const float xy[12] = {r[0], r[1], r[2], r[1], r[2], r[3], r[0], r[1], r[2], r[3], r[0], r[3]};
			// u across the goop map, v down it (0 its first row, its least z); the surface repeated over it,
			// once every kGoopTile pixels of the map
			const float u[6] = {0, 1, 1, 0, 1, 0}, v[6] = {0, 0, 1, 0, 1, 1};
			const float ru = (r[2] - r[0]) / kGoopTile, rv = (r[3] - r[1]) / kGoopTile;
			float uv[12], uv1[12];
			for (int k = 0; k < 6; k++) {
				uv[2 * k] = u[k] * ru, uv[2 * k + 1] = (1.f - v[k]) * rv;
				uv1[2 * k] = m[1] + m[0] * u[k], uv1[2 * k + 1] = m[3] + m[2] * v[k];
			}
			pica_bottom_map_chan(S.goopChan[i]);
			pica_bottom_tris2(S.goopSurf[i], S.goopMap[i], xy, uv, uv1, 2, 0xFFFFFF00u | sa, S.goopThreshold[i]);
		}
		// the markers: those under water (decomp patch 3ds-0079) before the water, so it washes over them,
		// the rest after; shines last of each
		auto markers = [&](bool under) {
		for (int pass = 0; pass < 2; pass++)
			for (int i = 0; i < S.nSpot; i++) {
				const uint8_t kind = S.spotKind[i] & 0x1F;
				if ((kind == TEXPREP_MARK_SHINE) != (pass == 1) || bool(S.spotKind[i] & 0x20) != under) continue;
				// covered from above (decomp patch 3ds-0079): two thirds, enclosed (a sewer) a quarter; never a
				// shine or a red coin
				const bool keep = kind == TEXPREP_MARK_SHINE || kind == TEXPREP_MARK_RED_COIN;
				const uint32_t ma = keep ? sa : (S.spotKind[i] & 0x40) ? sa / 4 : (S.spotKind[i] & 0x80) ? sa * 2 / 3 : sa;
				const float cx = S.spot[2 * i], cy = S.spot[2 * i + 1];
				if (s_markOk && s_markRect[kind][2]) {
					const uint8_t* r = s_markRect[kind];
					const float x0 = cx - float(r[2] / 2), y0 = cy - float(r[3] / 2), x1 = x0 + r[2], y1 = y0 + r[3];
					constexpr float W = TEXPREP_MARK_SHEET_W, H = TEXPREP_MARK_SHEET_H;
					const float u0 = r[0] / W, u1 = (r[0] + r[2]) / W, v0 = 1.f - r[1] / H, v1 = 1.f - (r[1] + r[3]) / H;
					const float xy[12] = {x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1};
					const float uv[12] = {u0, v0, u1, v0, u1, v1, u0, v0, u1, v1, u0, v1};
					pica_bottom_tris(&s_markTex, xy, uv, 2, 0xFFFFFF00u | ma);
					continue;
				}
				if (kind != TEXPREP_MARK_SHINE) continue;
				auto star = [&](float r, uint32_t rgba) {
					float xy[10 * 6];
					for (int p = 0; p < 5; p++) {
						const float ao = float(M_PI) * (-0.5f + 0.4f * float(p)), al = ao - float(M_PI) * 0.2f, ar = ao + float(M_PI) * 0.2f;
						const float ri = r * 0.45f;
						float* t = xy + p * 12;
						t[0] = cx, t[1] = cy, t[2] = cx + cosf(al) * ri, t[3] = cy + sinf(al) * ri, t[4] = cx + cosf(ao) * r, t[5] = cy + sinf(ao) * r;
						t[6] = cx, t[7] = cy, t[8] = cx + cosf(ao) * r, t[9] = cy + sinf(ao) * r, t[10] = cx + cosf(ar) * ri, t[11] = cy + sinf(ar) * ri;
					}
					pica_bottom_tris(nullptr, xy, nullptr, 10, rgba);
				};
				star(8.5f, 0x5A3A0000u | ma);
				star(6.5f, 0xFFD23000u | ma);
			}
		};
		markers(true);
		// the water: the pattern, two layers crossing as they scroll, through each block's mask (soft at its
		// half resolution); a block all water through the full mask
		if (s_waterPatOk && !L.water.empty() && s_ps.waterPat >= 0) {
			C3D_Tex* pat = &s_waterPat[s_ps.waterPat];
			const float t = float(s_ps.waterMs % 600000) / 1000.f;
			for (int by = v.by0; by <= v.by1; by++)
				for (int bx = v.bx0; bx <= v.bx1; bx++) {
					const uint64_t e = L.water[size_t(by) * L.nx + bx];
					if (!e) continue;
					C3D_Tex* m = e == 1 ? &s_waterFull : blockTex(e, true, true);
					if (!m) continue;
					const float x = float(bx * kB) - v.ox, y = float(by * kB) - v.oy;
					const float xy[12] = {x, y, x + kB, y, x + kB, y + kB, x, y, x + kB, y + kB, x, y + kB};
					// (the mask: v = 1 its top row, written top first)
					const float um[6] = {0, 1, 1, 0, 1, 0}, vm[6] = {1, 1, 0, 1, 0, 0};
					for (int layer = 0; layer < 2; layer++) {
						// (in the map's pixels, so the pattern runs on across blocks; each layer its own way)
						const float sc = layer ? 1.f / (kWaterTile * 1.37f) : 1.f / kWaterTile;
						const float du = layer ? -t * 0.042f : t * 0.034f, dv = layer ? t * 0.026f : t * 0.022f;
						float uv[12], uv1[12];
						for (int k = 0; k < 6; k++) {
							const float px = float(bx * kB) + um[k] * kB, py = float(by * kB) + (1.f - vm[k]) * kB;
							uv[2 * k] = px * sc + du, uv[2 * k + 1] = -py * sc + dv;
							uv1[2 * k] = um[k], uv1[2 * k + 1] = vm[k];
						}
						pica_bottom_tris2(pat, m, xy, uv, uv1, 2, 0xFFFFFF00u | (sa * kWaterAlpha >> 8), -1);
					}
				}
		}
		// the movers: each its sprite turned by its yaw about its origin (as the game turns its model: a
		// sprite pixel (lx, lz) from the origin lies at lx cos + lz sin, -lx sin + lz cos)
		if (S.nMover && !L.moverSheet.empty()) {
			if (s_moverTexFor != L.serial) {
				if (s_moverTexOk) C3D_TexDelete(&s_moverTex), s_moverTexOk = false;
				s_moverTexFor = L.serial;
				int tw = 8, th = 8;
				while (tw < L.moverW && tw < 1024) tw <<= 1;
				while (th < L.moverH && th < 1024) th <<= 1;
				C3D_TexInitParams p{};
				p.width = uint16_t(tw), p.height = uint16_t(th), p.maxLevel = 0, p.format = GPU_RGBA8, p.type = GPU_TEX_2D, p.onVram = false;
				if (!C3D_TexInitWithParams(&s_moverTex, nullptr, p))
					fprintf(stderr, "[map] movers' sheet %ux%u: no room for its %dx%d texture, movers not drawn\n", unsigned(L.moverW), unsigned(L.moverH), tw, th);
				else {
					C3D_TexSetFilter(&s_moverTex, GPU_LINEAR, GPU_LINEAR);
					C3D_TexSetWrap(&s_moverTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
					uint32_t* dst = (uint32_t*)s_moverTex.data;
					memset(dst, 0, size_t(tw) * th * 4);
					const int w = std::min<int>(L.moverW, tw), h = std::min<int>(L.moverH, th);
					for (int y = 0; y < h; y++)
						for (int x = 0; x < w; x++) {
							const uint8_t* c = &L.moverSheet[(size_t(y) * L.moverW + x) * 4];
							uint32_t m = 0;
							for (int b = 0; b < 3; b++) m |= ((x >> b) & 1u) << (2 * b) | ((y >> b) & 1u) << (2 * b + 1);
							dst[(size_t(y >> 3) * size_t(tw >> 3) + size_t(x >> 3)) * 64 + m] =
							    uint32_t(c[0]) << 24 | uint32_t(c[1]) << 16 | uint32_t(c[2]) << 8 | c[3];
						}
					C3D_TexFlush(&s_moverTex);
					s_moverTexOk = true;
					fprintf(stderr, "[map] movers' sheet %ux%u (texture %dx%d), %u kinds, %u placed\n", unsigned(L.moverW), unsigned(L.moverH), tw, th,
					        unsigned(L.sprites.size()), unsigned(L.moverSprite.size()));
				}
			}
			if (s_moverTexOk) {
				const float TW = s_moverTex.width, TH = s_moverTex.height;
				int order[kMoversMax];
				for (int i = 0; i < S.nMover; i++) order[i] = i;
				std::sort(order, order + S.nMover, [&S](int p, int q) { return S.moverY[p] < S.moverY[q]; });
				for (int oi = 0; oi < S.nMover; oi++) {
					const int i = order[oi];
					const Layer::Sprite& sp = L.sprites[size_t(S.moverSprite[i])];
					if (sp.x + sp.w > TW || sp.y + sp.h > TH) continue;  // (past a 1024-texel sheet)
					const float cx = S.mover[3 * i], cy = S.mover[3 * i + 1], mx = S.moverScale[2 * i], mz = S.moverScale[2 * i + 1];
					const float c = cosf(S.mover[3 * i + 2]), sn = sinf(S.mover[3 * i + 2]);
					const float lx[4] = {-sp.ox, sp.w - sp.ox, sp.w - sp.ox, -sp.ox}, lz[4] = {-sp.oy, -sp.oy, sp.h - sp.oy, sp.h - sp.oy};
					float qx[4], qy[4], qu[4], qv[4];
					for (int k = 0; k < 4; k++) {
						const float ax = lx[k] * mx, az = lz[k] * mz;
						qx[k] = cx + ax * c + az * sn, qy[k] = cy - ax * sn + az * c;
						qu[k] = (sp.x + lx[k] + sp.ox) / TW, qv[k] = 1.f - (sp.y + lz[k] + sp.oy) / TH;
					}
					const int o[6] = {0, 1, 2, 0, 2, 3};
					float xy[12], uv[12];
					for (int k = 0; k < 6; k++) xy[2 * k] = qx[o[k]], xy[2 * k + 1] = qy[o[k]], uv[2 * k] = qu[o[k]], uv[2 * k + 1] = qv[o[k]];
					pica_bottom_tris(&s_moverTex, xy, uv, 2, S.moverTint[i] | sa);
				}
			}
		}
		// Delfino Plaza's Shine shadow: the map darkened outside the dome's lit circle at Mario's height
		// (a mask over the circle's square, plain quads around it), under the markers as in the game
		if (const uint32_t e = s_ps.eclRgba; e & 0xFF) {
			const uint32_t rgba = (e & 0xFFFFFF00u) | (((e & 0xFF) * sa + 127) / 255);
			const float W = kScreenW, H = kScreenH;
			const float r = s_ps.eclR / L.upp, cx = (s_ps.eclX - L.x0) / L.upp - v.ox, cy = (s_ps.eclZ - L.z0) / L.upp - v.oy;
			if (r <= 0.f || !eclipseTex()) quad(nullptr, 0, 0, W, H, rgba);
			else {
				const float x0 = cx - r, y0 = cy - r, x1 = cx + r, y1 = cy + r;
				if (x1 > 0 && y1 > 0 && x0 < W && y0 < H) quad(&s_eclTex, x0, y0, 2 * r, 2 * r, rgba);
				// around the square: above and below it full width, then left and right of it
				const float ya = std::max(0.f, std::min(H, y0)), yb = std::max(0.f, std::min(H, y1));
				if (ya > 0) quad(nullptr, 0, 0, W, ya, rgba);
				if (yb < H) quad(nullptr, 0, yb, W, H - yb, rgba);
				if (yb > ya) {
					const float xa = std::max(0.f, std::min(W, x0)), xb = std::max(0.f, std::min(W, x1));
					if (xa > 0) quad(nullptr, 0, ya, xa, yb - ya, rgba);
					if (xb < W) quad(nullptr, xb, ya, W - xb, yb - ya, rgba);
				}
			}
		}
		// the game's tint over its picture (lighter as shines are collected): over the map's world, under
		// its markers
		for (int i = 0; i < s_ps.nTint; i++) {
			const uint32_t t = s_ps.tint[i];
			quad(nullptr, 0, 0, kScreenW, kScreenH, (t & 0xFFFFFF00u) | (((t & 0xFF) * sa + 127) / 255));
		}
		markers(false);
	};
	// the level faded from (only while the two cross), then the one shown over it
	if (k < 1.f) {
		const Layer& F = d->layers[size_t(s_ps.fromLayer)];
		stack(0, F, viewOf(F, px, py), a);
	}
	stack(1, D, dv, uint32_t(float(a) * k + 0.5f));
	// Mario over the map shown: an arrow the way he faces (his angle 0 faces +z, down the map), white under red
	const float sx = dv.mx - dv.ox, sy = dv.my - dv.oy, ang = float(s_marioDeg) * float(M_PI / 180.0);
	const float dx = sinf(ang), dy = cosf(ang);
	auto arrow = [&](float s, uint32_t rgba) {
		const float tip = 8.f * s, back = 5.f * s, half = 6.f * s;
		const float xy[6] = {sx + dx * tip, sy + dy * tip, sx - dx * back + dy * half, sy - dy * back - dx * half,
		                     sx - dx * back - dy * half, sy - dy * back + dx * half};
		pica_bottom_tris(nullptr, xy, nullptr, 1, rgba);
	};
	arrow(1.4f, 0xFFFFFF00u | a);
	arrow(1.f, 0xE0201C00u | a);
	if (s_ps.fade & 0xFF) quad(nullptr, 0, 0, kScreenW, kScreenH, s_ps.fade);
}

}  // namespace

// The game thread, as a stage's scene archive is chosen ("dolpic9.szs"): its map read for the bottom screen
// The game thread, each frame Delfino Plaza's Shine shadow is drawn (decomp patch 3ds-0086): the dome's
// centre and radius (world units), and the colour it darkens toward with its full strength in A
extern "C" void SMS3DS_MapEclipse(float x, float y, float z, float r, uint32_t rgba) {
	s_eclX = x, s_eclY = y, s_eclZ = z, s_eclR = r, s_eclRgba = rgba;
	s_eclAt = osGetTime();
}

extern "C" void SMS3DS_MapTint(const void* who, uint32_t rgba, int additive) {
	if (additive) {
		if (!s_tintAddSeen) s_tintAddSeen = true, fprintf(stderr, "[map] an additive tint (0x%08lX) left off the map\n", (unsigned long)rgba);
		return;
	}
	int i = 0;
	while (i < s_nTint && s_tint[i].who != who) i++;
	if (i == s_nTint) {
		if (s_nTint == 4) return;
		s_nTint++;
		fprintf(stderr, "[map] tint over the map: 0x%08lX\n", (unsigned long)rgba);
	}
	s_tint[i].who = who, s_tint[i].rgba = rgba;
}
extern "C" int SMS3DS_TouchScreenOn(void);  // main.cpp: settings.txt touch_screen (off: no map read)
extern "C" void SMS3DS_MapStage(const char* arcName) {
	s_nTint = 0;
	s_eclAt = 0;
	char scene[32] = {};
	for (size_t i = 0; i + 1 < sizeof scene && arcName[i] && arcName[i] != '.'; i++) scene[i] = arcName[i];
	s_bridgeHold = strncmp(scene, "monte", 5) == 0;
	MapData* d = nullptr;
	if (s_slotCount && SMS3DS_TouchScreenOn() && packOpen()) {
		const uint64_t t0 = osGetTime();
		d = new MapData;
		d->scene = scene;
		const float* heights = nullptr;
		int n = 0;
		if (mapprepLayers(scene, &heights, &n)) {
			for (int i = 0; i < n; i++) {
				char name[48];
				snprintf(name, sizeof name, "%s-l%d", scene, i);
				Layer L;
				L.yLo = heights[i * 2], L.yHi = heights[i * 2 + 1];
				if (loadLayer(name, L)) d->layers.push_back(std::move(L));
			}
		} else {
			Layer L;
			if (loadLayer(scene, L)) d->layers.push_back(std::move(L));
		}
		if (d->layers.empty()) {
			fprintf(stderr, "[map] %s: no map in the pack\n", scene);
			delete d, d = nullptr;
		} else {
			fprintf(stderr, "[map] %s: %u layer(s), %ux%u px, grid read in %u ms\n", scene, unsigned(d->layers.size()),
			        unsigned(d->layers[0].w), unsigned(d->layers[0].h), unsigned(osGetTime() - t0));
		}
	}
	s_haveMap = d != nullptr;
	s_live = false;  // (until its free play begins)
	s_earlyAt = 0;
	s_layer = 0;  // (a pending change of layer left from the last stage is dropped at its next frame)
	if (MapData* old = s_pending.exchange(d ? d : kNone); old && old != kNone) delete old;  // (never shown: no textures)
}

// The game thread, each stage frame: the screen's fade
extern "C" void SMS3DS_MapFade(uint32_t rgb, int cover, uint32_t appRgb) {
	s_fadeRgb = rgb & 0xFFFFFF, s_fadeCover = cover, s_appFade = appRgb, s_movieStop = false;
}
// A full-screen movie begins (decomp patch 3ds-0056, TMovieDirector): the map stops until the stage's next frame.
extern "C" void SMS3DS_MapMovie(void) { s_movieStop = true; }

// The game thread, each frame of free play: where Mario is
extern "C" void SMS3DS_MapMarkers(const float* xyz, const uint8_t* kind, int n) {
	n = std::min(std::max(n, 0), kSpotsMax);
	for (int i = 0; i < n; i++) s_spotXyz[3 * i] = xyz[3 * i], s_spotXyz[3 * i + 1] = xyz[3 * i + 1], s_spotXyz[3 * i + 2] = xyz[3 * i + 2], s_spotKind[i] = kind[i];
	s_spotN = n;
}
// The game thread, each frame of free play: the stage's movers as its pack places them (x, z pairs) and their
// models' names, its layers' one after another; 0 before its map is read
extern "C" int SMS3DS_MapMoverPlaces(float* xz, char (*model)[32], int max) {
	MapData* d = s_pending.load();
	if (!d || d == kNone) d = s_shown;  // (as SMS3DS_MapMario reads it)
	if (!d) return 0;
	int n = 0;
	for (Layer& L : d->layers) {
		L.moverBase = n;
		for (size_t i = 0; i < L.moverSprite.size() && n < max; i++, n++) {
			xz[2 * n] = L.moverXz[2 * i], xz[2 * n + 1] = L.moverXz[2 * i + 1];
			snprintf(model[n], sizeof model[n], "%s", i < L.moverModel.size() ? L.moverModel[i].c_str() : "");
			// a canopy is drawn where it is placed, no live object behind it: group 9, not looked for
			if (i < L.moverStatic.size() && L.moverStatic[i]) xz[2 * n] = NAN, xz[2 * n + 1] = 9000.f;
		}
	}
	return n;
}
// The game thread, each frame of free play (from decomp patch 3ds-0079's SMS3DS_MapMovers); n 0 at a stage clear
extern "C" void SMS3DS_MapMoversLive(const float* live, int n) {
	n = std::min(std::max(n, 0), kMoversMax);
	if (n < s_moverN) s_moverN = n;
	for (int i = 0; i < kMoverF * n; i++) s_moverLive[i] = live[i];
	s_moverN = n;
}
// The game thread, each frame of play (main.cpp, from SMS3DS_MapGoop); n 0 at a stage clear
extern "C" void SMS3DS_MapGoopSet(const float* geo, const int* dims, const uint8_t* const* bytes, const unsigned* degree, int n) {
	(void)degree;
	n = std::min(std::max(n, 0), kGoopMax);
	if (n < s_goopN.load()) s_goopN.store(n);  // (shrinks first: the render thread reads only what is set)
	for (int i = 0; i < n; i++) {
		GoopSrc& g = s_goopIn[i];
		g.x0 = geo[4 * i], g.z0 = geo[4 * i + 1], g.texel = geo[4 * i + 2];
		g.lw = dims[7 * i], g.lh = dims[7 * i + 1], g.threshold = dims[7 * i + 6];
		g.map = bytes[3 * i], g.surf = bytes[3 * i + 2];
		g.sfmt = uint32_t(dims[7 * i + 3]), g.sw = uint32_t(dims[7 * i + 4]), g.sh = uint32_t(dims[7 * i + 5]);
	}
	s_goopN.store(n);
}
// The game thread, each frame of a stage's opening: where Mario starts (read ahead, #250)
extern "C" void SMS3DS_MapEarly(const float* p) {
	if (s_live) return;
	s_marioX = p[0], s_marioY = p[1], s_marioZ = p[2];
	if (s_earlyAt) return;
	s_earlyAt = osGetTime();
	MapData* d = s_pending.load();
	if (!d || d == kNone) d = s_shown;
	if (!d || d == kNone || d->layers.empty() || !s_pack || s_pre.load()) return;
	// the first screen and a ring around it, the map's blocks and its water masks: one read per stretch of
	// the pack (gaps under 16 KB read through: the blocks were written in the map's order)
	const uint64_t t0 = osGetTime();
	const Layer& L = d->layers[0];
	const View v = viewOf(L, 0.f, 0.f);
	std::vector<const MapprepBlock*> want;
	for (int by = std::max(0, v.by0 - kPrePad); by <= std::min(int(L.ny) - 1, v.by1 + kPrePad); by++)
		for (int bx = std::max(0, v.bx0 - kPrePad); bx <= std::min(int(L.nx) - 1, v.bx1 + kPrePad); bx++) {
			const size_t i = size_t(by) * L.nx + bx;
			if (!(L.grid[i] & MAPPREP_SOLID))
				if (const MapprepBlock* b = findBlock(L.grid[i])) want.push_back(b);
			if (i < L.water.size() && L.water[i] > 1)
				if (const MapprepBlock* b = findBlock(L.water[i])) want.push_back(b);
		}
	std::sort(want.begin(), want.end(), [](const MapprepBlock* x, const MapprepBlock* y) { return x->offset < y->offset; });
	want.erase(std::unique(want.begin(), want.end()), want.end());
	if (want.empty()) return;
	Preload* pre = new Preload;
	std::vector<std::pair<uint64_t, uint32_t>> idx;
	std::vector<uint8_t> run;
	uint32_t reads = 0;
	for (size_t i = 0; i < want.size();) {
		size_t j = i + 1;
		while (j < want.size() && want[j]->offset <= want[j - 1]->offset + want[j - 1]->bytes + 16384) j++;
		const uint32_t from = want[i]->offset, to = want[j - 1]->offset + want[j - 1]->bytes;
		run.resize(to - from);
		reads++;
		if (fseek(s_pack, long(from), SEEK_SET) != 0 || fread(run.data(), 1, run.size(), s_pack) != run.size()) {
			delete pre;
			return;
		}
		for (size_t k = i; k < j; k++) {
			idx.push_back({want[k]->hash, uint32_t(pre->data.size())});
			pre->data.insert(pre->data.end(), run.begin() + (want[k]->offset - from), run.begin() + (want[k]->offset - from + want[k]->bytes));
		}
		i = j;
	}
	std::sort(idx.begin(), idx.end());
	for (auto& e : idx) pre->hash.push_back(e.first), pre->at.push_back(e.second);
	s_preFor = d;
	s_pre.store(pre);
	fprintf(stderr, "[map] read with the stage: %u blocks around Mario's start, %u KB in %u reads, %u ms\n", unsigned(want.size()),
	        unsigned(pre->data.size() >> 10), unsigned(reads), unsigned(osGetTime() - t0));
}
extern "C" void SMS3DS_MapMario(const float* p, int deg) {
	s_marioX = p[0], s_marioY = p[1], s_marioZ = p[2], s_marioDeg = deg;
	s_marioAt = osGetTime();
	if (!s_live) s_liveAt = s_marioAt;
	s_live = true;
	// the layer: the narrowest height range he is in whose map covers where he stands (Delfino Plaza's two
	// rooms share their heights and lie apart); the render thread reads s_shown, this the map it will show
	MapData* d = s_pending.load();
	if (!d || d == kNone) d = s_shown;  // (read without a lock: freed only half a second after it is replaced)
	if (!d || d->layers.size() < 2) return;
	// A level under the rest (Pianta Village's underside: a layer after the first, open below) is his from
	// a little above where its picture is cut (-1,000): the walkways under the village climb past the cut.
	constexpr float kUnderReach = 200.f;
	int best = 0;
	float bestSpan = 1e38f;
	for (size_t i = 0; i < d->layers.size(); i++) {
		const Layer& L = d->layers[i];
		const bool inside = p[0] >= L.x0 && p[0] <= L.x0 + L.w * L.upp && p[2] >= L.z0 && p[2] <= L.z0 + L.h * L.upp;
		const bool under = i > 0 && L.yLo < -1e29f && L.yHi < 1e29f;
		const float top = under ? L.yHi + kUnderReach : L.yHi, span = L.yHi - L.yLo;
		if (p[1] >= L.yLo && p[1] < top && inside && span < bestSpan) best = int(i), bestSpan = span;
	}
	if (s_bridgeHold && fabsf(p[0]) < 600.f && p[2] > 11000.f && p[2] < 18100.f) best = s_layer;
	// a change kept for a few frames before it is shown (a ledge's edge, a jump past a ceiling's rim)
	static int want = -1, wantFrames;
	if (best == s_layer) want = -1;
	else if (best != want) want = best, wantFrames = 1;
	else if (++wantFrames >= 4) s_layer = best, want = -1;
}

// The HUD redrawn whole each frame while a map is under it (gx3ds_backend.cpp, SMS3DS_HudRedrawChanges)
extern "C" int SMS3DS_MapShown(void) { return s_haveMap; }

// The main thread, each pass of its loop: the touch screen (down: the stylus is on it, at px, py).
// A touch that starts on FLUDD's tank is the tank's (main.cpp), not a pan.
extern "C" void SMS3DS_MapTouch(int down, int px, int py) {
	static bool dragging, ignored;
	static int lastX, lastY;
	if (!down) {
		if (dragging && (s_panX != 0 || s_panY != 0)) s_panLift = osGetTime();
		dragging = ignored = false;
		return;
	}
	if (!dragging && !ignored) {
		if (px >= 224 && py >= 144) {
			ignored = true;
			return;
		}
		// a pan left to ease back that was not done yet starts from where it is shown
		if (const uint64_t lift = s_panLift; lift) {
			const uint64_t now = osGetTime();
			const float k = now <= lift + kPanBackMs ? 1.f : now >= lift + kPanBackMs + kPanEaseMs ? 0.f : 1.f - float(now - lift - kPanBackMs) / kPanEaseMs;
			s_panX = s_panX * k, s_panY = s_panY * k;
		}
		s_panLift = 0;
		dragging = true, lastX = px, lastY = py;
		return;
	}
	if (ignored) return;
	s_panX = s_panX - float(px - lastX), s_panY = s_panY - float(py - lastY);
	lastX = px, lastY = py;
}

// At startup: the map drawn under the HUD
// At startup: the pack's index read, the block slots and their loader made, the map drawn under the HUD
extern "C" void SMS3DS_MapInit(void) {
	if (!packOpen()) return;
	s_markOk = markersLoad();
	fprintf(stderr, "[map] markers: %s\n", s_markOk ? "read" : "none (sdmc:/sms/etc1/" TEXPREP_MARK_NAME ")");
	s_waterPatOk = waterLoad();
	fprintf(stderr, "[map] water patterns: %s\n", s_waterPatOk ? "read" : "none (sdmc:/sms/etc1/" TEXPREP_WATER_NAME ")");
	s_wslots = new Slot[kWSlots];
	for (; s_waterPatOk && s_wslotCount < kWSlots; s_wslotCount++) {
		C3D_TexInitParams p{};
		p.width = kB / 2, p.height = kB / 2, p.maxLevel = 0, p.format = GPU_L4, p.type = GPU_TEX_2D, p.onVram = false;
		C3D_Tex& t = s_wslots[s_wslotCount].tex;
		if (!C3D_TexInitWithParams(&t, nullptr, p)) break;
		C3D_TexSetFilter(&t, GPU_LINEAR, GPU_LINEAR);
		C3D_TexSetWrap(&t, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	}
	s_slots = new Slot[kSlots];
	for (; s_slotCount < kSlots; s_slotCount++) {
		C3D_TexInitParams p{};
		p.width = kB, p.height = kB, p.maxLevel = 0, p.format = GPU_ETC1, p.type = GPU_TEX_2D, p.onVram = false;
		C3D_Tex& t = s_slots[s_slotCount].tex;
		if (!C3D_TexInitWithParams(&t, nullptr, p)) break;
		C3D_TexSetFilter(&t, GPU_NEAREST, GPU_NEAREST);
		C3D_TexSetWrap(&t, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	}
	LightEvent_Init(&s_wake, RESET_ONESHOT);
	// (beside the main thread, above it: see loaderMain)
	if (!s_slotCount || !threadCreate(loaderMain, nullptr, 16u << 10, 0x18, -2, true)) {
		fprintf(stderr, "[map] no block slots or loader: no map\n");
		s_slotCount = 0;
		return;
	}
	fprintf(stderr, "[map] %d block slots (%d KB)\n", s_slotCount, s_slotCount * int(kEtcBytes) >> 10);
	pica_set_bottom_under(prepare, paintNow);
	pica_set_hud_layer(1);  // (the HUD kept in its own layer over the map: redrawn only where it changes)
}
