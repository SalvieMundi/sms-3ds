// texconv (texconv.h): a GX texture in its final PICA form, as textureForMap makes it.
#include "texconv.h"

#include <algorithm>
#include <string.h>

namespace gx {
void decodeTexture(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* tlut, uint32_t tlutFmt,
                   uint8_t* out);
uint32_t texLevelBytes(uint32_t fmt, uint32_t w, uint32_t h);
}  // namespace gx

static const uint32_t kMaxSide = 1024;  // gx3ds_backend.cpp's kMaxTexSide

static inline uint32_t pow2Side(uint32_t v) {
	uint32_t p = 8;
	while (p < v && p < kMaxSide) p <<= 1;
	return p;
}

int texconvMipLevels(uint32_t fmt, uint32_t w, uint32_t h, uint8_t minFilter, int8_t maxLod8) {
	// textureForMap: a min filter with mipmaps (GX_NEAR_MIP_NEAR and up), a max LOD of 1 or more
	// (the sampler holds it in sixteenths, J3D sets it from the header's eighths), GX formats up
	// to RGBA8 but I8, sides powers of 2: its levels down to 8x8.
	int n = 1;
	if (minFilter >= 2 && fmt != 1 && fmt <= 6 && (w & (w - 1)) == 0 && (h & (h - 1)) == 0) {
		const int maxLod = maxLod8 < 0 ? 0 : maxLod8 / 8;
		while (n <= maxLod && (w >> n) >= 8 && (h >> n) >= 8) n++;
	}
	return n;
}

uint32_t texconvLevelBytes(int tf, uint32_t w, uint32_t h) {
	switch (tf) {
	case PICA_TF_RGBA8: return w * h * 4;
	case PICA_TF_RGB8: return w * h * 3;
	case PICA_TF_RGB565:
	case PICA_TF_RGBA5551:
	case PICA_TF_RGBA4:
	case PICA_TF_LA8: return w * h * 2;
	case PICA_TF_L4:
	case PICA_TF_I4:
	case PICA_TF_ETC1: return w * h / 2;
	default: return w * h;  // L8, I8, LA4, ETC1A4
	}
}

int texconvSmallFormat(const uint8_t* px, size_t n, uint32_t fmt, uint32_t tlutFmt, const TexconvOptions& o) {
	// The same tests, in the same order, as gx3ds_backend.cpp's smallTexFormat (its comments say why).
	const bool in16 = o.tex16 == 2 || (o.tex16 == 1 && fmt == 14);
	bool grey = true, opaque = true, alpha1 = true, fit565 = !in16, fit5551 = !in16, fit4 = !in16, intensity = true, grey4 = true;
	auto w5 = [](uint8_t v) { return uint8_t((v & 0xF8) | v >> 5) == v; };
	for (size_t i = 0; i < n; i++, px += 4) {
		const uint8_t r = px[0], g = px[1], b = px[2], a = px[3];
		if (a != 255) {
			opaque = false;
			if (a != 0) alpha1 = false;
		}
		if (r != g || g != b) grey = false;
		if (a != r) intensity = false;
		if (grey4 && (r % 17 || a % 17)) grey4 = false;
		if (fit5551 || fit565) {
			const bool rb = w5(r) && w5(b);
			fit565 = fit565 && rb && uint8_t((g & 0xFC) | g >> 6) == g;
			fit5551 = fit5551 && rb && w5(g);
		}
		fit4 = fit4 && r % 17 == 0 && g % 17 == 0 && b % 17 == 0 && a % 17 == 0;
		if (!grey && !opaque && !alpha1 && !fit4) break;
	}
	const bool ci = fmt == 8 || fmt == 9 || fmt == 10;
	if (grey && grey4 && o.tex4 && (opaque || intensity)) return opaque ? PICA_TF_L4 : PICA_TF_I4;
	if (grey && intensity && !opaque) return PICA_TF_I8;
	if (grey && grey4 && !opaque) return PICA_TF_LA4;
	if (grey) return opaque ? PICA_TF_L8 : PICA_TF_LA8;
	if (in16) {
		if (opaque) return PICA_TF_RGB565;
		if (alpha1) return PICA_TF_RGBA5551;
		if (fmt == 5 || (ci && tlutFmt == 2)) return PICA_TF_RGBA4;
		return PICA_TF_RGBA8;
	}
	if (opaque) return fit565 ? PICA_TF_RGB565 : fit5551 ? PICA_TF_RGBA5551 : fit4 ? PICA_TF_RGBA4 : PICA_TF_RGB8;
	if (alpha1 && fit5551) return PICA_TF_RGBA5551;
	if (fit4) return PICA_TF_RGBA4;
	if (o.rgb5a3Rgba4 && (fmt == 5 || (ci && tlutFmt == 2))) return PICA_TF_RGBA4;
	return PICA_TF_RGBA8;
}

static inline uint32_t morton8(uint32_t x, uint32_t y) {
	return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}

void texconvTile(uint8_t* dst, uint32_t w, uint32_t h, const uint8_t* rgba, int tf) {
	// pica_draw.c's tex_swizzle and tex_swizzle_small: 8x8 tiles, Morton order inside, rows from
	// the bottom; texels packed as there.
	if (tf == PICA_TF_L4 || tf == PICA_TF_I4) memset(dst, 0, w * h / 2);
	uint16_t* d16 = reinterpret_cast<uint16_t*>(dst);
	uint32_t* d32 = reinterpret_cast<uint32_t*>(dst);
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t* row = rgba + size_t(h - 1 - y) * w * 4;
		const uint32_t tileRow = (y >> 3) * (w >> 3) * 64;
		for (uint32_t x = 0; x < w; x++) {
			const uint8_t* p = row + x * 4;
			const uint32_t i = tileRow + (x >> 3) * 64 + morton8(x & 7, y & 7);
			switch (tf) {
			case PICA_TF_RGBA8: d32[i] = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; break;
			case PICA_TF_RGB565: d16[i] = uint16_t((p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3); break;
			case PICA_TF_RGBA5551: d16[i] = uint16_t((p[0] >> 3) << 11 | (p[1] >> 3) << 6 | (p[2] >> 3) << 1 | p[3] >> 7); break;
			case PICA_TF_RGBA4: d16[i] = uint16_t((p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4); break;
			case PICA_TF_LA8: d16[i] = uint16_t(p[0] << 8 | p[3]); break;
			case PICA_TF_LA4: dst[i] = uint8_t((p[0] & 0xF0) | p[3] >> 4); break;
			case PICA_TF_L4:
			case PICA_TF_I4: dst[i >> 1] = uint8_t(i & 1 ? (dst[i >> 1] & 0x0F) | (p[0] & 0xF0) : (dst[i >> 1] & 0xF0) | p[0] >> 4); break;
			case PICA_TF_RGB8:
				dst[3 * i] = p[2];
				dst[3 * i + 1] = p[1];
				dst[3 * i + 2] = p[0];
				break;
			default: dst[i] = p[0]; break;  // L8, I8
			}
		}
	}
}

bool texconvMake(const uint8_t* data, uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* tlut, uint32_t tlutFmt, int mipLevels,
                 TexconvUse use, const TexconvOptions& o, TexconvResult* out) {
	// textureForMap's path for a texture neither a movie's nor rewritten lately, step for step.
	if (o.reduce == 1 || o.reduce == 2) return false;  // (their halvings: made at upload only)
	const bool persp3d = use == TEXCONV_3D;
	const bool picture2d = use == TEXCONV_2D && mipLevels == 1 && w <= 256 && h <= 256;
	const bool bigFlat = persp3d && mipLevels == 1 && w >= 64 && h >= 64;
	const bool i8Direct = fmt == 1 && !(picture2d && o.hudHalf) && !(o.reduce == 3 && bigFlat);
	uint32_t pw = pow2Side(w), ph = pow2Side(h);
	if (i8Direct) {
		// uploadI8 (i8ToL8, not a movie's): the intensities as PICA_TF_I8, nearest to the power-of-2
		// size, one level; the average and lowest value over the data's first w*h bytes, as it takes them.
		std::vector<uint8_t> dec(size_t(w) * h * 4), sc(size_t(pw) * ph * 4);
		gx::decodeTexture(data, fmt, w, h, nullptr, 0, dec.data());
		for (uint32_t y = 0; y < ph; y++)
			for (uint32_t x = 0; x < pw; x++) memcpy(&sc[(size_t(y) * pw + x) * 4], &dec[(size_t(y * h / ph) * w + x * w / pw) * 4], 4);
		uint64_t sum = 0;
		uint8_t lo = 255;
		for (uint32_t i = 0; i < w * h; i++) sum += data[i], lo = data[i] < lo ? data[i] : lo;
		const uint32_t avg = uint32_t(sum / (w * h));
		out->avg = avg * 0x01010101u, out->minA = lo;
		out->data.assign(texconvLevelBytes(PICA_TF_I8, pw, ph), 0);
		texconvTile(out->data.data(), pw, ph, sc.data(), PICA_TF_I8);
		out->tf = PICA_TF_I8, out->pw = pw, out->ph = ph, out->levels = 1, out->extra = 0, out->half = false;
		return true;
	}
	int levels = 1;
	const uint32_t bytes0 = gx::texLevelBytes(fmt, w, h);
	if (mipLevels > 1) {
		bool blank = true;
		for (uint32_t i = 0; i < bytes0 && blank; i++) blank = data[i] == 0;
		if (blank || o.mips == 2 || (o.mips == 1 && mipLevels >= 3 && w * h <= 256u * 256u)) levels = mipLevels;
	}
	int maxReduce = 0;
	if (levels == 1)
		while (maxReduce < 2 && (pw >> (maxReduce + 1)) >= 8 && (ph >> (maxReduce + 1)) >= 8) maxReduce++;
	const int extra = o.reduce == 3 && bigFlat ? maxReduce : 0;
	// Decoded, every level, to pick the format from all their texels.
	std::vector<uint8_t> dec;
	size_t levelOff[16] = {0}, total = 0;
	for (int l = 0; l < levels; l++) {
		levelOff[l] = total;
		total += size_t(w >> l) * (h >> l) * 4;
	}
	dec.resize(total);
	const uint8_t* lp = data;
	for (int l = 0; l < levels; l++) {
		if (l) lp += gx::texLevelBytes(fmt, w >> (l - 1), h >> (l - 1));
		gx::decodeTexture(lp, fmt, w >> l, h >> l, tlut, tlutFmt, dec.data() + levelOff[l]);
	}
	int tf = texconvSmallFormat(dec.data(), total / 4, fmt, tlutFmt, o);
	const bool half = picture2d && o.hudHalf && pw >= 16 && ph >= 16;
	if (half) pw >>= 1, ph >>= 1;
	if (picture2d && o.hudRgba4 && tf == PICA_TF_RGBA8) tf = PICA_TF_RGBA4;
	std::vector<uint8_t> scaled;
	const uint8_t* src = dec.data();
	if (half) {
		// textureForMap's box filter, the outermost rows and columns the picture's own.
		scaled.resize(size_t(pw) * ph * 4);
		for (uint32_t y = 0; y < ph; y++) {
			uint32_t y0 = y * h / ph, y1 = std::max(y0 + 1, (y + 1) * h / ph);
			if (y == 0) y1 = 1;
			if (y == ph - 1) y0 = h - 1, y1 = h;
			for (uint32_t x = 0; x < pw; x++) {
				uint32_t x0 = x * w / pw, x1 = std::max(x0 + 1, (x + 1) * w / pw);
				if (x == 0) x1 = 1;
				if (x == pw - 1) x0 = w - 1, x1 = w;
				uint32_t sum[4] = {0, 0, 0, 0}, n = 0;
				for (uint32_t yy = y0; yy < y1; yy++)
					for (uint32_t xx = x0; xx < x1; xx++, n++)
						for (int c = 0; c < 4; c++) sum[c] += dec[(size_t(yy) * w + xx) * 4 + c];
				for (int c = 0; c < 4; c++) scaled[(size_t(y) * pw + x) * 4 + c] = uint8_t((sum[c] + n / 2) / n);
			}
		}
		src = scaled.data();
	} else if (pw != w || ph != h) {  // nearest resample to the power-of-two size
		scaled.resize(size_t(pw) * ph * 4);
		for (uint32_t y = 0; y < ph; y++) {
			const uint8_t* row = dec.data() + size_t(y * h / ph) * w * 4;
			uint8_t* q = scaled.data() + size_t(y) * pw * 4;
			for (uint32_t x = 0; x < pw; x++) memcpy(q + x * 4, row + (x * w / pw) * 4, 4);
		}
		src = scaled.data();
	}
	{  // average colour and lowest alpha of level 0
		uint64_t sum[4] = {0, 0, 0, 0};
		uint8_t lo = 255;
		const size_t px = size_t(pw) * ph;
		for (size_t i = 0; i < px; i++) {
			for (int c = 0; c < 4; c++) sum[c] += src[i * 4 + c];
			lo = src[i * 4 + 3] < lo ? src[i * 4 + 3] : lo;
		}
		out->minA = lo;
		out->avg = uint32_t(sum[0] / px) << 24 | uint32_t(sum[1] / px) << 16 | uint32_t(sum[2] / px) << 8 | uint32_t(sum[3] / px);
	}
	const int held = levels > 1 ? levels : 1 + extra;
	size_t all = 0;
	for (int l = 0; l < held; l++) all += texconvLevelBytes(tf, pw >> l, ph >> l);
	out->data.assign(all, 0);
	uint8_t* d = out->data.data();
	texconvTile(d, pw, ph, src, tf);
	d += texconvLevelBytes(tf, pw, ph);
	if (levels > 1) {
		for (int l = 1; l < levels; l++) {
			texconvTile(d, pw >> l, ph >> l, dec.data() + levelOff[l], tf);
			d += texconvLevelBytes(tf, pw >> l, ph >> l);
		}
	} else {
		std::vector<uint8_t> chain[2];
		const uint8_t* lv = src;
		for (int l = 1; l <= extra; l++) {  // each level the 2x2 averages of the one before
			const uint32_t lw = pw >> l, lh = ph >> l, sw = pw >> (l - 1);
			std::vector<uint8_t>& c = chain[(l - 1) & 1];
			c.resize(size_t(lw) * lh * 4);
			for (uint32_t y = 0; y < lh; y++) {
				const uint8_t* r0 = lv + size_t(2 * y) * sw * 4;
				const uint8_t* r1 = r0 + size_t(sw) * 4;
				uint8_t* q = c.data() + size_t(y) * lw * 4;
				for (uint32_t x = 0; x < lw; x++, r0 += 8, r1 += 8, q += 4)
					for (int k = 0; k < 4; k++) q[k] = uint8_t((r0[k] + r0[4 + k] + r1[k] + r1[4 + k] + 2) >> 2);
			}
			texconvTile(d, lw, lh, c.data(), tf);
			d += texconvLevelBytes(tf, lw, lh);
			lv = c.data();
		}
	}
	out->tf = tf, out->pw = pw, out->ph = ph, out->levels = held, out->extra = levels > 1 ? 0 : extra, out->half = half;
	return true;
}
