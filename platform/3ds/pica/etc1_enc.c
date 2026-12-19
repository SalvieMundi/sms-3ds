/* ETC1 and ETC1A4 encoding for PICA textures (pica_draw.c: PICA_TF_ETC1, PICA_TF_ETC1A4).
 *
 * Layout on the PICA: 8x8 tiles in memory order from the image's bottom (as the other formats),
 * each holding four 4x4 ETC1 blocks (left-bottom, right-bottom, left-top, right-top in image
 * terms: the tile's first block row is its lower one), each block's 64-bit word stored
 * little-endian; ETC1A4 puts a 64-bit word of 4-bit alpha before each block. Inside a block,
 * texel (x, y) counts y from the block's first row as stored, which is the lower one in the
 * image, and is texel x * 4 + y of the block's index and alpha bits.
 *
 * Encoding: for each block both splits into two 4x2 or 2x4 halves are tried. A half's base colour
 * is its average, quantised as a 5-bit pair with a 3-bit difference when the two halves are close
 * enough, else as two 4-bit colours. ETC1 adds the same offset to red, green and blue, so for
 * a texel the best offset is the one nearest to the mean of its three differences from the base
 * (exact while no channel clips); each half's table is the one with the least such error, and
 * the split with the smaller error over all three channels (clipped as decoded) is kept. With
 * alpha (ETC1A4), texels under half alpha do not count towards a half's colour. */
#include "etc1_enc.h"

#include <stdint.h>
#include <string.h>

static const int kMod[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* One half: its texels (block index i = x * 4 + y), the base colour (decoded), and the table and
 * texel indices it gets; returns the error over all three channels. */
static uint32_t half_fit(const uint8_t (*px)[4], const uint8_t* use, const int* idx, int n, const int base[3], int* table,
                         uint32_t* msb, uint32_t* lsb)
{
	int e[8];
	const int bsum = base[0] + base[1] + base[2];
	for (int k = 0; k < n; k++) {
		const uint8_t* p = px[idx[k]];
		e[k] = p[0] + p[1] + p[2] - bsum; /* 3 x the best offset for this texel */
	}
	uint32_t best = 0xFFFFFFFFu;
	int bt = 0;
	for (int t = 0; t < 8; t++) {
		const int a = 3 * kMod[t][0], b = 3 * kMod[t][1];
		uint32_t err = 0;
		for (int k = 0; k < n; k++) {
			if (!use[idx[k]]) continue;
			const int v = e[k] < 0 ? -e[k] : e[k];
			const int da = v - a, db = v - b;
			const uint32_t ea = (uint32_t)(da * da), eb = (uint32_t)(db * db);
			err += ea < eb ? ea : eb;
		}
		if (err < best) {
			best = err;
			bt = t;
		}
	}
	*table = bt;
	uint32_t err = 0;
	for (int k = 0; k < n; k++) {
		const int v = e[k] < 0 ? -e[k] : e[k];
		const int a = kMod[bt][0], b = kMod[bt][1];
		const int big = (v - 3 * a) * (v - 3 * a) > (v - 3 * b) * (v - 3 * b);
		const int neg = e[k] < 0;
		const int m = (neg ? -1 : 1) * (big ? b : a);
		/* index: 0 +a, 1 +b, 2 -a, 3 -b (msb: negative, lsb: the larger one) */
		const int i = idx[k];
		if (neg) *msb |= 1u << i;
		if (big) *lsb |= 1u << i;
		if (!use[i]) continue;
		const uint8_t* p = px[i];
		for (int c = 0; c < 3; c++) {
			const int d = p[c] - clamp255(base[c] + m);
			err += (uint32_t)(d * d);
		}
	}
	return err;
}

/* One block: px[x * 4 + y] RGBA (y from the block's first row as stored), use[] the texels that
 * count. */
static uint64_t encode_block(const uint8_t (*px)[4], const uint8_t* use, uint32_t* errOut)
{
	uint64_t bestWord = 0;
	uint32_t bestErr = 0xFFFFFFFFu;
	for (int flip = 0; flip < 2; flip++) {
		int idx[2][8], n[2] = {0, 0};
		for (int x = 0; x < 4; x++)
			for (int y = 0; y < 4; y++) {
				const int h = flip ? (y >= 2) : (x >= 2);
				idx[h][n[h]++] = x * 4 + y;
			}
		int avg[2][3];
		for (int h = 0; h < 2; h++) {
			int sum[3] = {0, 0, 0}, cnt = 0;
			for (int k = 0; k < 8; k++)
				if (use[idx[h][k]]) {
					for (int c = 0; c < 3; c++) sum[c] += px[idx[h][k]][c];
					cnt++;
				}
			for (int c = 0; c < 3; c++) avg[h][c] = cnt ? (sum[c] + cnt / 2) / cnt : 0;
		}
		int q5[2][3], q4[2][3];
		int diffOk = 1;
		for (int h = 0; h < 2; h++)
			for (int c = 0; c < 3; c++) {
				q5[h][c] = (avg[h][c] * 31 + 127) / 255;
				q4[h][c] = (avg[h][c] * 15 + 127) / 255;
			}
		for (int c = 0; c < 3; c++) {
			const int d = q5[1][c] - q5[0][c];
			if (d < -4 || d > 3) diffOk = 0;
		}
		int base[2][3];
		for (int h = 0; h < 2; h++)
			for (int c = 0; c < 3; c++)
				base[h][c] = diffOk ? (q5[h][c] << 3 | q5[h][c] >> 2) : (q4[h][c] << 4 | q4[h][c]);
		uint32_t msb = 0, lsb = 0;
		int table[2];
		const uint32_t err = half_fit(px, use, idx[0], 8, base[0], &table[0], &msb, &lsb) +
		                     half_fit(px, use, idx[1], 8, base[1], &table[1], &msb, &lsb);
		if (err >= bestErr) continue;
		bestErr = err;
		uint32_t hi;
		if (diffOk)
			hi = (uint32_t)q5[0][0] << 27 | (uint32_t)((q5[1][0] - q5[0][0]) & 7) << 24 | (uint32_t)q5[0][1] << 19 |
			     (uint32_t)((q5[1][1] - q5[0][1]) & 7) << 16 | (uint32_t)q5[0][2] << 11 |
			     (uint32_t)((q5[1][2] - q5[0][2]) & 7) << 8 | 1u << 1;
		else
			hi = (uint32_t)q4[0][0] << 28 | (uint32_t)q4[1][0] << 24 | (uint32_t)q4[0][1] << 20 | (uint32_t)q4[1][1] << 16 |
			     (uint32_t)q4[0][2] << 12 | (uint32_t)q4[1][2] << 8;
		hi |= (uint32_t)table[0] << 5 | (uint32_t)table[1] << 2 | (uint32_t)flip;
		bestWord = (uint64_t)hi << 32 | (uint64_t)(msb << 16 | (lsb & 0xFFFF));
	}
	*errOut = bestErr;
	return bestWord;
}

/* ---- The searching encoder (Etc1Effort, etc1_enc.h) ----
 * For each half, each table the cheap estimate ranks among the best rtab: the base refitted to the
 * texels' chosen offsets (iters times) and quantised, then the 27 bases one step around it tried
 * for the best `tables` tables, every texel taking the best of its four offsets as decoded
 * (clipped). The difference mode's pair, when the two halves' best 5-bit bases are too far apart,
 * is retried with one half's base held and the other's moved into range. Measured on the disc's
 * textures (mean PSNR against the decoded CMPR, time against the fast encoder): fast 32.8 dB;
 * refit of the 2 best tables once 36.1 dB, about 7 times; all 8 twice and 1 table's 27 bases
 * 37.9 dB (with the exact ones counted), about 25 times. */

/* The exact error of a half for an 8-bit base and table; the texels' index bits into msb/lsb. */
static uint32_t half_eval(const uint8_t (*px)[4], const uint8_t* use, const int* idx, int n, const int base[3], int t,
                          uint32_t* msb, uint32_t* lsb)
{
	const int a = kMod[t][0], b = kMod[t][1];
	const int mods[4] = {a, b, -a, -b};
	int col[4][3]; /* the four colours as decoded */
	for (int m = 0; m < 4; m++)
		for (int c = 0; c < 3; c++) col[m][c] = clamp255(base[c] + mods[m]);
	uint32_t err = 0;
	for (int k = 0; k < n; k++) {
		const int i = idx[k];
		const uint8_t* p = px[i];
		uint32_t best = 0xFFFFFFFFu;
		int bi = 0;
		for (int m = 0; m < 4; m++) {
			const int d0 = p[0] - col[m][0], d1 = p[1] - col[m][1], d2 = p[2] - col[m][2];
			const uint32_t e = (uint32_t)(d0 * d0 + d1 * d1 + d2 * d2);
			if (e < best) best = e, bi = m;
		}
		if (msb) {
			if (bi & 2) *msb |= 1u << i;
			if (bi & 1) *lsb |= 1u << i;
		}
		if (use[i]) err += best;
	}
	return err;
}

static inline int expand(int q, int bits) { return bits == 5 ? (q << 3 | q >> 2) : (q << 4 | q); }

typedef struct {
	int q[3], t;
	uint32_t err;
} HalfFit;

/* The best base (bits-bit) and table for a half. */
static HalfFit half_search(const uint8_t (*px)[4], const uint8_t* use, const int* idx, int n, int bits, const Etc1Effort* ef)
{
	const int maxq = (1 << bits) - 1;
	int avg[3] = {0, 0, 0}, cnt = 0;
	for (int k = 0; k < n; k++)
		if (use[idx[k]]) {
			for (int c = 0; c < 3; c++) avg[c] += px[idx[k]][c];
			cnt++;
		}
	for (int c = 0; c < 3; c++) avg[c] = cnt ? (avg[c] + cnt / 2) / cnt : 0;
	HalfFit cand[8];
	for (int t = 0; t < 8; t++) cand[t].err = 0xFFFFFFFFu, cand[t].t = t, cand[t].q[0] = cand[t].q[1] = cand[t].q[2] = 0;
	/* the tables to refit: the ef->rtab best by the fast encoder's estimate (texels' luminance
	 * offsets from the average against the table's two steps) */
	int pick[8] = {0, 1, 2, 3, 4, 5, 6, 7};
	if (ef->rtab < 8) {
		uint32_t est[8];
		const int bsum = avg[0] + avg[1] + avg[2];
		for (int t = 0; t < 8; t++) {
			const int a = 3 * kMod[t][0], b = 3 * kMod[t][1];
			uint32_t e = 0;
			for (int k = 0; k < n; k++) {
				if (!use[idx[k]]) continue;
				const uint8_t* p = px[idx[k]];
				int v = p[0] + p[1] + p[2] - bsum;
				if (v < 0) v = -v;
				const int da = v - a, db = v - b;
				const uint32_t ea = (uint32_t)(da * da), eb = (uint32_t)(db * db);
				e += ea < eb ? ea : eb;
			}
			est[t] = e;
		}
		for (int i = 0; i < 8; i++)
			for (int j = i + 1; j < 8; j++)
				if (est[pick[j]] < est[pick[i]]) {
					const int x = pick[i];
					pick[i] = pick[j];
					pick[j] = x;
				}
	}
	for (int pi = 0; pi < ef->rtab && pi < 8; pi++) {
		const int t = pick[pi];
		const int a = kMod[t][0], b = kMod[t][1];
		const int mods[4] = {a, b, -a, -b};
		int base[3] = {avg[0], avg[1], avg[2]};
		for (int it = 0; it < ef->iters; it++) {
			int sum[3] = {0, 0, 0}, c2 = 0;
			int col[4][3];
			for (int m = 0; m < 4; m++)
				for (int c = 0; c < 3; c++) col[m][c] = clamp255(base[c] + mods[m]);
			for (int k = 0; k < n; k++) {
				if (!use[idx[k]]) continue;
				const uint8_t* p = px[idx[k]];
				uint32_t best = 0xFFFFFFFFu;
				int bm = 0;
				for (int m = 0; m < 4; m++) {
					const int d0 = p[0] - col[m][0], d1 = p[1] - col[m][1], d2 = p[2] - col[m][2];
					const uint32_t e = (uint32_t)(d0 * d0 + d1 * d1 + d2 * d2);
					if (e < best) best = e, bm = mods[m];
				}
				for (int c = 0; c < 3; c++) sum[c] += p[c] - bm;
				c2++;
			}
			if (!c2) break;
			for (int c = 0; c < 3; c++) {
				const int v = sum[c] >= 0 ? (sum[c] + c2 / 2) / c2 : -((-sum[c] + c2 / 2) / c2);
				base[c] = v < 0 ? 0 : v > 255 ? 255 : v;
			}
		}
		HalfFit f;
		f.t = t;
		int eb[3];
		for (int c = 0; c < 3; c++) {
			f.q[c] = (base[c] * maxq + 127) / 255;
			eb[c] = expand(f.q[c], bits);
		}
		f.err = half_eval(px, use, idx, n, eb, t, 0, 0);
		cand[t] = f;
	}
	/* the best ef->tables tables, then the bases one step around each */
	int order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
	for (int i = 0; i < 8; i++)
		for (int j = i + 1; j < 8; j++)
			if (cand[order[j]].err < cand[order[i]].err) {
				const int x = order[i];
				order[i] = order[j];
				order[j] = x;
			}
	HalfFit best = cand[order[0]];
	for (int i = 0; i < ef->tables && i < 8; i++) {
		const HalfFit c0 = cand[order[i]];
		for (int dr = -1; dr <= 1; dr++)
			for (int dg = -1; dg <= 1; dg++)
				for (int db = -1; db <= 1; db++) {
					const int q[3] = {c0.q[0] + dr, c0.q[1] + dg, c0.q[2] + db};
					if (q[0] < 0 || q[1] < 0 || q[2] < 0 || q[0] > maxq || q[1] > maxq || q[2] > maxq) continue;
					const int eb[3] = {expand(q[0], bits), expand(q[1], bits), expand(q[2], bits)};
					const uint32_t e = half_eval(px, use, idx, n, eb, c0.t, 0, 0);
					if (e < best.err) {
						best.err = e;
						best.t = c0.t;
						memcpy(best.q, q, sizeof q);
					}
				}
	}
	return best;
}

/* The best table for a half with its 5-bit base fixed (q). */
static HalfFit half_fixed(const uint8_t (*px)[4], const uint8_t* use, const int* idx, int n, const int q[3], const Etc1Effort* ef)
{
	const int eb[3] = {expand(q[0], 5), expand(q[1], 5), expand(q[2], 5)};
	HalfFit f;
	memcpy(f.q, q, sizeof f.q);
	f.t = 0;
	f.err = 0xFFFFFFFFu;
	/* tables nearest the texels' spread around the base first (as half_search) */
	int pick[8] = {0, 1, 2, 3, 4, 5, 6, 7};
	if (ef->rtab < 8) {
		uint32_t est[8];
		const int bsum = eb[0] + eb[1] + eb[2];
		for (int t = 0; t < 8; t++) {
			const int a = 3 * kMod[t][0], b = 3 * kMod[t][1];
			uint32_t e = 0;
			for (int k = 0; k < n; k++) {
				if (!use[idx[k]]) continue;
				const uint8_t* p = px[idx[k]];
				int v = p[0] + p[1] + p[2] - bsum;
				if (v < 0) v = -v;
				const int da = v - a, db = v - b;
				const uint32_t ea = (uint32_t)(da * da), eb2 = (uint32_t)(db * db);
				e += ea < eb2 ? ea : eb2;
			}
			est[t] = e;
		}
		for (int i = 0; i < 8; i++)
			for (int j = i + 1; j < 8; j++)
				if (est[pick[j]] < est[pick[i]]) {
					const int x = pick[i];
					pick[i] = pick[j];
					pick[j] = x;
				}
	}
	for (int pi = 0; pi < ef->rtab + 1 && pi < 8; pi++) {
		const int t = pick[pi];
		const uint32_t e = half_eval(px, use, idx, n, eb, t, 0, 0);
		if (e < f.err) f.err = e, f.t = t;
	}
	return f;
}

static int diff_ok(const int a[3], const int b[3])
{
	for (int c = 0; c < 3; c++) {
		const int d = b[c] - a[c];
		if (d < -4 || d > 3) return 0;
	}
	return 1;
}

static uint64_t encode_block_hq(const uint8_t (*px)[4], const uint8_t* use, uint32_t* errOut, const Etc1Effort* ef)
{
	uint64_t bestWord = 0;
	uint32_t bestErr = 0xFFFFFFFFu;
	for (int flip = 0; flip < 2; flip++) {
		int idx[2][8], n[2] = {0, 0};
		for (int x = 0; x < 4; x++)
			for (int y = 0; y < 4; y++) {
				const int h = flip ? (y >= 2) : (x >= 2);
				idx[h][n[h]++] = x * 4 + y;
			}
		for (int diff = 0; diff < 2; diff++) {
			HalfFit f0, f1;
			if (!diff) {
				f0 = half_search(px, use, idx[0], 8, 4, ef);
				f1 = half_search(px, use, idx[1], 8, 4, ef);
			} else {
				f0 = half_search(px, use, idx[0], 8, 5, ef);
				f1 = half_search(px, use, idx[1], 8, 5, ef);
				if (!diff_ok(f0.q, f1.q)) {
					/* one half held, the other moved into range: the better of the two ways */
					int q1[3], q0[3];
					for (int c = 0; c < 3; c++) {
						q1[c] = f1.q[c] < f0.q[c] - 4 ? f0.q[c] - 4 : f1.q[c] > f0.q[c] + 3 ? f0.q[c] + 3 : f1.q[c];
						q0[c] = f0.q[c] < f1.q[c] - 3 ? f1.q[c] - 3 : f0.q[c] > f1.q[c] + 4 ? f1.q[c] + 4 : f0.q[c];
					}
					const HalfFit a1 = half_fixed(px, use, idx[1], 8, q1, ef), b0 = half_fixed(px, use, idx[0], 8, q0, ef);
					if (f0.err + a1.err <= b0.err + f1.err) f1 = a1;
					else f0 = b0;
				}
			}
			const uint32_t err = f0.err + f1.err;
			if (err >= bestErr) continue;
			bestErr = err;
			const int bits = diff ? 5 : 4;
			const int e0[3] = {expand(f0.q[0], bits), expand(f0.q[1], bits), expand(f0.q[2], bits)};
			const int e1[3] = {expand(f1.q[0], bits), expand(f1.q[1], bits), expand(f1.q[2], bits)};
			uint32_t msb = 0, lsb = 0;
			half_eval(px, use, idx[0], 8, e0, f0.t, &msb, &lsb);
			half_eval(px, use, idx[1], 8, e1, f1.t, &msb, &lsb);
			uint32_t hi;
			if (diff)
				hi = (uint32_t)f0.q[0] << 27 | (uint32_t)((f1.q[0] - f0.q[0]) & 7) << 24 | (uint32_t)f0.q[1] << 19 |
				     (uint32_t)((f1.q[1] - f0.q[1]) & 7) << 16 | (uint32_t)f0.q[2] << 11 | (uint32_t)((f1.q[2] - f0.q[2]) & 7) << 8 |
				     1u << 1;
			else
				hi = (uint32_t)f0.q[0] << 28 | (uint32_t)f1.q[0] << 24 | (uint32_t)f0.q[1] << 20 | (uint32_t)f1.q[1] << 16 |
				     (uint32_t)f0.q[2] << 12 | (uint32_t)f1.q[2] << 8;
			hi |= (uint32_t)f0.t << 5 | (uint32_t)f1.t << 2 | (uint32_t)flip;
			bestWord = (uint64_t)hi << 32 | (uint64_t)(msb << 16 | (lsb & 0xFFFF));
		}
	}
	*errOut = bestErr;
	return bestWord;
}

uint64_t etc1_encode_tex(void* dst, uint32_t w, uint32_t h, const uint8_t* rgba, int alpha, const Etc1Effort* ef)
{
	uint64_t total = 0;
	/* (written a byte copy at a time: a caller's buffer need not be 8-aligned, and the console's CPU faults
	 * on an 8-byte store that is not) */
	uint8_t* out = (uint8_t*)dst;
#define PUT64(v) do { const uint64_t put_ = (v); memcpy(out, &put_, 8); out += 8; } while (0)
	uint8_t px[16][4], use[16];
	/* One colour throughout, every texel counting: the same 8 bytes for that colour every time, so
	 * kept and handed out again (the maps' flat areas: water, ground, the void) */
	uint32_t memoKey[16], memoErr[16];
	uint64_t memoBlock[16];
	memset(memoKey, 0xFF, sizeof memoKey); /* (no colour is 0xFFFFFFFF: colours are 24-bit) */
	for (uint32_t ty = 0; ty < h; ty += 8)
		for (uint32_t tx = 0; tx < w; tx += 8)
			for (int b = 0; b < 4; b++) {
				const uint32_t bx = tx + (b & 1) * 4, by = ty + (b >> 1) * 4; /* by: rows from the image's bottom */
				uint64_t aw = 0;
				for (int x = 0; x < 4; x++)
					for (int y = 0; y < 4; y++) {
						const uint8_t* p = rgba + ((size_t)(h - 1 - (by + y)) * w + bx + x) * 4;
						const int i = x * 4 + y;
						memcpy(px[i], p, 4);
						use[i] = !alpha || p[3] >= 128;
						if (alpha) aw |= (uint64_t)((p[3] * 15 + 127) / 255) << (4 * i);
					}
				int any = 0;
				for (int i = 0; i < 16; i++) any |= use[i];
				if (!any) memset(use, 1, sizeof use); /* all transparent: any colour */
				if (alpha) PUT64(aw);
				uint32_t err;
				int flat = 1;
				for (int i = 0; i < 16 && flat; i++) flat = use[i] && px[i][0] == px[0][0] && px[i][1] == px[0][1] && px[i][2] == px[0][2];
				if (flat) {
					const uint32_t key = (uint32_t)px[0][0] << 16 | (uint32_t)px[0][1] << 8 | px[0][2];
					const uint32_t slot = (key ^ key >> 8 ^ key >> 16) & 15;
					if (memoKey[slot] != key) {
						memoBlock[slot] = ef->fast ? encode_block((const uint8_t (*)[4])px, use, &memoErr[slot])
						                           : encode_block_hq((const uint8_t (*)[4])px, use, &memoErr[slot], ef);
						memoKey[slot] = key;
					}
					PUT64(memoBlock[slot]);
					err = memoErr[slot];
				} else {
					PUT64(ef->fast ? encode_block((const uint8_t (*)[4])px, use, &err) : encode_block_hq((const uint8_t (*)[4])px, use, &err, ef));
				}
				total += err;
			}
#undef PUT64
	return total;
}
