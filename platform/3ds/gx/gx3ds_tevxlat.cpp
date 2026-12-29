// Host-side bridge that lets the offline matprep tool bake materials through the game's exact TEV
// translation core (gx3ds_tevcore.inc), rather than reimplementing it. It supplies the file-scope
// globals and helpers the core expects -- its OWN State (not the game's), r_fmt, efbRowScale and
// hashBytes -- then #includes the core and exposes a bake entry point.
//
// hashBytes here is the __3DS__ branch copied verbatim from gx_fifo.cpp: the console/Azahar game
// builds that branch, and a baked key only hits the runtime cache if it is computed the same way,
// so this x86 host tool must use the 3DS arithmetic (which is portable -- the prefetch is a hint).
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <math.h>

#include "gx_internal.h"       // namespace gx: State, BP_*/XFR_*/VF_* constants, hashBytes declaration
#include "gx3ds_tevsym.h"      // tevSymCompile, tevSymCompileChoice, tevSymError, TevSymIn/Out (global ns)
#include "slab_alloc.h"        // SlabMap (the core's s_tevSymChoice memo)
#include "../pica/pica_draw.h"  // PicaState, PicaTex, PICA_MAX_TEX

// The core lives in namespace gx (gx3ds_backend.cpp opens it); everything it reads as a file-scope
// name must be in gx too, so the whole bridge is wrapped in it.
namespace gx {

// The core reads these as file-scope globals; the tool fills them per material before baking.
State rs;
uint32_t r_fmt;
float g_efbRows = 1.0f;
float efbRowScale() { return g_efbRows; }
bool s_verbose = false;  // tevLogOnce reads it; the tool keeps the core's logging quiet
uint32_t s_tevSymChecks = 0, s_tevSymCompiles = 0, s_tevSymUsed = 0;  // core's solver counters

// BP_3DS_STENCIL is the port's own 3DS stencil register (gx3ds_backend.cpp defines it there); it is
// not in gx_internal.h, so the core needs it defined here before the include.
const uint32_t BP_3DS_STENCIL = 0x6F;

// hashBytes: the exact __3DS__ branch from gx_fifo.cpp, so keys match the console/Azahar game.
inline uint32_t hashRotl(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }
inline uint32_t hashMix(uint32_t h) {
	h ^= h >> 15;
	h *= 0x85EBCA77u;
	h ^= h >> 13;
	h *= 0xC2B2AE3Du;
	h ^= h >> 16;
	return h;
}
uint64_t hashBytes(const void* data, size_t n, uint64_t seed) {
	const uint32_t P1 = 0x9E3779B1u, P2 = 0x85EBCA77u, P3 = 0xC2B2AE3Du, P4 = 0x27D4EB2Fu;
	const uint8_t* p = static_cast<const uint8_t*>(data);
	const uint32_t s0 = uint32_t(seed) ^ uint32_t(n), s1 = uint32_t(seed >> 32) ^ 0x165667B1u;
	uint32_t a = s0 + P1 + P2, b = s0 + P2, c = s1, d = s1 - P1;
	size_t left = n;
	while (left >= 16) {
		__builtin_prefetch(p + 128);
		uint32_t w[4];
		memcpy(w, p, 16);
		a = hashRotl(a + w[0] * P2, 13) * P1;
		b = hashRotl(b + w[1] * P2, 13) * P1;
		c = hashRotl(c + w[2] * P2, 13) * P1;
		d = hashRotl(d + w[3] * P2, 13) * P1;
		p += 16;
		left -= 16;
	}
	while (left >= 4) {
		uint32_t w;
		memcpy(&w, p, 4);
		a = hashRotl(a + w * P3, 17) * P4;
		b ^= a;
		p += 4;
		left -= 4;
	}
	uint32_t w = 0;
	memcpy(&w, p, left);
	a = hashRotl(a + (w + uint32_t(left)) * P3, 17) * P4;
	const uint32_t hi = hashMix(hashRotl(a, 1) + hashRotl(b, 7) + hashRotl(c, 12) + hashRotl(d, 18) + uint32_t(n));
	const uint32_t lo = hashMix((a ^ hashRotl(c, 16)) * P2 + (b ^ hashRotl(d, 16)) * P3 + s1);
	return (uint64_t(hi) << 32) | lo;
}

#include "gx3ds_tevcore.inc"  // readTev / translateTev[Fallback] / tevSymImprove / tevCacheKey, etc.

}  // namespace gx

// The core's SlabMap memo uses slab::alloc/release (a 3DS pool in the backend). The host tool has no
// such pool and allocates only a handful of small nodes, so a plain malloc/free backing is enough.
namespace slab {
void* alloc(size_t bytes) { return malloc(bytes); }
void release(void* p, size_t) { free(p); }
}  // namespace slab

// Apply a GX display list (big-endian, as GD writes it) to the tool's register file with the game
// back end's rules (gx_fifo.cpp writeBPImpl / writeXF): a BP_MASK write masks only the next BP write,
// and a write to the TEV registers 0xE0-0xE7 with bit 23 set is a konst colour (rs.kreg). Returns 1, or
// minus the offset of an opcode a material's list should not contain.
extern "C" int gxbake_apply_dl(const uint8_t* p, uint32_t n) {
	using namespace gx;
	auto rd32 = [&](uint32_t i) {
		return uint32_t(p[i]) << 24 | uint32_t(p[i + 1]) << 16 | uint32_t(p[i + 2]) << 8 | p[i + 3];
	};
	uint32_t bpMask = 0xFFFFFF;
	uint32_t i = 0;
	while (i < n) {
		const uint8_t op = p[i++];
		switch (op) {
		case 0x00:  // NOP (GDPadCurr32's padding)
		case 0x48:  // invalidate the vertex cache
			break;
		case 0x08:  // CP register: index byte + value (vertex format state, not material state)
			i += 5;
			break;
		case 0x10: {  // XF: header (count-1)<<16 | address, then the words
			if (i + 4 > n) return -int(i);
			const uint32_t h = rd32(i);
			i += 4;
			uint32_t addr = h & 0xFFFF;
			const uint32_t count = (h >> 16) + 1;
			for (uint32_t k = 0; k < count && i + 4 <= n; k++, i += 4, addr++) {
				const uint32_t w = rd32(i);
				if (addr < XF_MEM_WORDS) rs.xfMem[addr] = w;
				else if (addr >= XF_REG_BASE && addr < XF_REG_BASE + XF_REG_COUNT) rs.xfReg[addr - XF_REG_BASE] = w;
			}
			break;
		}
		case 0x20: case 0x28: case 0x30: case 0x38:  // indexed XF loads (matrices from arrays)
			i += 4;
			break;
		case 0x40:  // call a display list: address + size
			i += 8;
			break;
		case 0x61: {  // BP
			if (i + 4 > n) return -int(i);
			const uint32_t v = rd32(i);
			i += 4;
			const uint32_t reg = v >> 24;
			uint32_t data = v & 0xFFFFFF;
			if (reg == BP_MASK) {
				bpMask = data;
				break;
			}
			if (bpMask != 0xFFFFFF) {
				data = (rs.bp[reg] & ~bpMask) | (data & bpMask);
				bpMask = 0xFFFFFF;
			}
			if (reg >= BP_TEV_REG && reg < BP_TEV_REG + 8 && (data & 0x800000)) rs.kreg[reg & 7] = data;
			else rs.bp[reg] = data;
			break;
		}
		default:
			return -int(i - 1);
		}
	}
	return 1;
}
extern "C" uint32_t gxbake_kreg(uint32_t i) { return gx::rs.kreg[i & 7]; }
extern "C" uint32_t gxbake_xfreg(uint32_t i) { return gx::rs.xfReg[i % gx::XF_REG_COUNT]; }
// The depth and blend modes the applied material left (BP ZMODE, CMODE0): whether its shapes' triangles
// may be reordered (runOrderWhy), as the arena decides when it stores them after that material's list.
extern "C" void gxbake_pe(uint32_t* zmode, uint32_t* cmode0) {
	*zmode = gx::rs.bp[gx::BP_ZMODE];
	*cmode0 = gx::rs.bp[gx::BP_CMODE0];
}
// Where a packed format's per-vertex matrix indices sit (gx::vtxFmtLayout), or ~0 when it has none.
extern "C" uint32_t gxbake_mtx_offset(uint32_t fmt) {
	return (fmt & gx::VF_MTX) ? gx::vtxFmtLayout(fmt).mtx : ~0u;
}

// ---- models.pak bake (modelprep.cpp) ------------------------------------------------------------
// The same steps the back end takes for a TEV cache miss on a J3D draw with all its textures bound
// (gx3ds_backend.cpp, the general branch): readTev, the key, translateTevFallback, tevSymImprove.
// Entries are what modelpak::EntryHead + stages + TevSetup lay out.
#include "../modelprep/modelpak.h"

extern "C" uint64_t gxbake_hash(const void* p, size_t n, uint64_t seed) { return gx::hashBytes(p, n, seed); }
extern "C" uint32_t gxbake_layout() { return gx::tevPackLayout(); }
extern "C" uint32_t gxbake_stage_bytes() { return uint32_t(sizeof(PicaTevStage) * PICA_MAX_STAGES); }
extern "C" uint32_t gxbake_tev_bytes() { return uint32_t(sizeof(gx::TevSetup)); }

// The register file before a material's list: zero, but for what a draw finds there that no material
// writes. GXInit's swap tables (a one-stage TEV block writes none, and the translation reads table 0);
// the frame's scissor and EFB format, which the key hashes (the game sets them once a frame).
extern "C" void gxbake_reset_frame(uint32_t scissorTL, uint32_t scissorBR, uint32_t peControl) {
	using namespace gx;
	memset(&rs, 0, sizeof rs);
	r_fmt = 0;
	static const uint32_t kSwap[8] = {0x4, 0xE, 0x0, 0xC, 0x5, 0xD, 0xA, 0xE};  // RGBA, RRRA, GGGA, BBBA
	for (int i = 0; i < 8; i++) rs.bp[BP_TEV_KSEL + i] = kSwap[i];
	rs.bp[BP_SCISSOR_TL] = scissorTL;
	rs.bp[BP_SCISSOR_BR] = scissorBR;
	rs.bp[BP_PE_CONTROL] = peControl;
	// PREV, which no material writes and the key always holds: white, as the game keeps it
	// (11-bit signed components: r, a in the low register, b, g in the high one).
	rs.bp[BP_TEV_REG] = rs.bp[BP_TEV_REG + 1] = 0x0FF0FFu;
}

// One entry for vertex format fmt from the register file as the material's list left it. Returns 1
// (out filled, entryBytes long), or why none: -1 more than three textures (the key then holds the
// textures themselves), -2 a goop mask's step that may fold (decided per draw by the texture).
// (text, if given: the key's inputs, as tevKeyText prints them; for matching a game's misses.)
extern "C" int gxbake_bake(uint32_t fmt, uint8_t* out, char* text, size_t textBytes) {
	using namespace gx;
	r_fmt = fmt;
	TevSetup tev;
	readTev(tev);
	if (tev.nPairs > PICA_MAX_TEX) return -1;
	if (foldMayApply(tev)) return -2;
	bool pwhite[kMaxPairs];
	PicaTex* ptex[kMaxPairs];
	for (int p = 0; p < kMaxPairs; p++) pwhite[p] = p >= tev.nPairs, ptex[p] = nullptr;
	// Each texture's size and format, from the image registers the material's list wrote, as the game
	// notes them per draw (drawTriangles); its average and lowest alpha come from the pixels, which
	// only the goop-mask fold and the past-three-textures path read, neither baked.
	for (int p = 0; p < tev.nPairs; p++) {
		const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, tev.pairMap[p])];
		tev.pairTexels[p] = ((img0 & 0x3FF) + 1) * (((img0 >> 10) & 0x3FF) + 1);
		tev.pairFmt[p] = uint8_t((img0 >> 20) & 15);
	}
	const uint64_t key = tevCacheKey(tev, pwhite, tev.nPairs, false, ptex);
	if (text) tevKeyText(text, textBytes, tev, pwhite, tev.nPairs);
	PicaState st;
	memset(&st, 0, sizeof st);
	bool translated = translateTevFallback(tev, pwhite, st);
	// The solver's memo of each structure's winning variant (s_tevSymChoice) is emptied first: the game
	// reuses the variant a structure's first colours chose for its later colours (an animated colour's
	// frames), which keyed by structure alone makes the result depend on what came first. Baked
	// without it, each material gets the solver's full decision for its own colours, whatever the
	// walk's order.
	s_tevSymChoice.clear();
	tevSymImprove(tev, pwhite, st, translated);
	// A stage's konst selection when the stage reads no konst, and a swap table no stage selects: left
	// over from the material's block
	// variant (or the previous draw, in the game), keyed by neither and read by nothing after the
	// translation, so stored as 0 (the same combiner then gives the same entry).
	for (uint32_t s = 0; s < 16; s++)
		if (s >= tev.numStages || (!tevStageKonstC(tev.colorEnv[s]) && !tevStageKonstA(tev.alphaEnv[s]))) tev.ksel[s] = 0;
	const uint32_t swapUsed = tevSwapUsed(tev.alphaEnv, tev.numStages, 1);  // (and the tables no stage selects)
	for (int i = 0; i < 4; i++)
		if (!((swapUsed >> i) & 1)) tev.swap[i] = 0;
	const uint32_t sb = gxbake_stage_bytes(), eb = modelpak::entryBytes(sb, uint32_t(sizeof tev));
	memset(out, 0, eb);
	modelpak::EntryHead h;
	h.key = key;
	h.translated = translated ? 1 : 0;
	h.nstages = st.nstages;
	h.bufRgb = st.buf_rgb;
	h.bufAlpha = st.buf_alpha;
	h.bufColor = st.buf_color;
	memcpy(out, &h, sizeof h);
	memcpy(out + sizeof h, st.stage, sb);
	memcpy(out + sizeof h + sb, &tev, sizeof tev);
	return 1;
}

// Where tevSymImprove's two error measurements sit in the entry's TevSetup: they come from the solver's
// memo (what it met before), not from the key, so the tool leaves them out when comparing two bakes.
extern "C" uint32_t gxbake_symerr_off() { return uint32_t(offsetof(gx::TevSetup, symErrOld)); }
// The per-texture notes (pairConst to pairMinA): the game keeps the draw's own when it serves an entry.
extern "C" uint32_t gxbake_notes_off() { return uint32_t(offsetof(gx::TevSetup, pairConst)); }
extern "C" uint32_t gxbake_notes_end() { return uint32_t(offsetof(gx::TevSetup, nUnits)); }
