// The system font's GameCube button glyphs drawn as the 3DS's buttons. JUTResFont::drawChar_scale
// (sms-pc-port's prompt hook) asks port_button_glyph for each character of the system font and draws
// the GX RGBA8 64x64 image it returns in place of the glyph cell, in its own colours (the text's
// alpha still fades it, and a dark text colour, the drop shadow, tints it). The images are drawn
// here from shapes: nothing comes from the disc. Characters without an image (null) keep the font's.
//
// The font's button characters (as sms-pc-port's gx_prompts.cpp lists them) and what the 3DS shows,
// after the port's mapping (pad_3ds.c): @ A, # B, + X, 0xA5 Y as round buttons; < L, > R and $ Z (on
// ZL) as shoulder buttons; % the C-stick as the New 3DS's C-Stick nub.
#include <malloc.h>
#include <stdio.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

extern "C" float pica_efb_pixel_aspect(void);  // pica_draw.c: one EFB pixel's width over its height

namespace {

const int kCell = 64;  // the hook's image size
const int kSub = 4;    // samples per pixel side (anti-aliasing)

// Strokes of a letter: segments in letter units (x about -0.5..0.5, y -0.6..0.6 down), drawn with a
// thickness. Arcs are kept as short segments.
struct Seg {
	float x0, y0, x1, y1;
};
struct Strokes {
	Seg s[48];
	int n = 0;
	void line(float x0, float y0, float x1, float y1)
	{
		if (n < 48) s[n++] = {x0, y0, x1, y1};
	}
	// From angle a0 to a1 (degrees, 0 right, 90 down) around (cx, cy).
	void arc(float cx, float cy, float r, float a0, float a1, int steps)
	{
		for (int i = 0; i < steps; i++) {
			const float t0 = (a0 + (a1 - a0) * i / steps) * 3.14159265f / 180.0f;
			const float t1 = (a0 + (a1 - a0) * (i + 1) / steps) * 3.14159265f / 180.0f;
			line(cx + r * cosf(t0), cy + r * sinf(t0), cx + r * cosf(t1), cy + r * sinf(t1));
		}
	}
};

Strokes letterStrokes(char c)
{
	Strokes k;
	switch (c) {
	case 'A':
		k.line(-0.48f, 0.6f, 0.0f, -0.6f);
		k.line(0.0f, -0.6f, 0.48f, 0.6f);
		k.line(-0.27f, 0.14f, 0.27f, 0.14f);
		break;
	case 'B':  // a stem and two bowls
		k.line(-0.38f, -0.6f, -0.38f, 0.6f);
		k.line(-0.38f, -0.6f, 0.06f, -0.6f);
		k.arc(0.06f, -0.31f, 0.29f, -90, 90, 8);
		k.line(0.06f, -0.02f, -0.38f, -0.02f);
		k.line(-0.38f, -0.02f, 0.1f, -0.02f);
		k.arc(0.1f, 0.29f, 0.31f, -90, 90, 8);
		k.line(0.1f, 0.6f, -0.38f, 0.6f);
		break;
	case 'X':
		k.line(-0.45f, -0.6f, 0.45f, 0.6f);
		k.line(0.45f, -0.6f, -0.45f, 0.6f);
		break;
	case 'Y':
		k.line(-0.46f, -0.6f, 0.0f, 0.02f);
		k.line(0.46f, -0.6f, 0.0f, 0.02f);
		k.line(0.0f, 0.02f, 0.0f, 0.6f);
		break;
	case 'L':
		k.line(-0.32f, -0.6f, -0.32f, 0.6f);
		k.line(-0.32f, 0.6f, 0.38f, 0.6f);
		break;
	case 'R':  // a stem, a bowl and a leg
		k.line(-0.36f, -0.6f, -0.36f, 0.6f);
		k.line(-0.36f, -0.6f, 0.06f, -0.6f);
		k.arc(0.06f, -0.3f, 0.3f, -90, 90, 8);
		k.line(0.06f, 0.0f, -0.36f, 0.0f);
		k.line(0.0f, 0.0f, 0.42f, 0.6f);
		break;
	case 'Z':
		k.line(-0.4f, -0.6f, 0.4f, -0.6f);
		k.line(0.4f, -0.6f, -0.4f, 0.6f);
		k.line(-0.4f, 0.6f, 0.4f, 0.6f);
		break;
	case 'C':
		k.arc(0.06f, 0.0f, 0.58f, 45, 315, 16);
		break;
	}
	return k;
}

float segDist2(const Seg& s, float x, float y)
{
	const float dx = s.x1 - s.x0, dy = s.y1 - s.y0;
	const float l2 = dx * dx + dy * dy;
	float t = l2 > 0 ? ((x - s.x0) * dx + (y - s.y0) * dy) / l2 : 0;
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	const float ex = s.x0 + t * dx - x, ey = s.y0 + t * dy - y;
	return ex * ex + ey * ey;
}

enum Shape { ROUND, SHOULDER, NUB };

struct Glyph {
	Shape shape;
	const char* label;
};

// Row-major RGBA to GX RGBA8: 4x4 tiles, each an AR half then a GB half.
void toGxRgba8(const uint8_t* rgba, uint8_t* out)
{
	size_t o = 0;
	for (int by = 0; by < kCell; by += 4)
		for (int bx = 0; bx < kCell; bx += 4)
			for (int half = 0; half < 2; half++)
				for (int y = 0; y < 4; y++)
					for (int x = 0; x < 4; x++) {
						const uint8_t* p = rgba + ((by + y) * kCell + bx + x) * 4;
						out[o++] = half ? p[1] : p[3];
						out[o++] = half ? p[2] : p[0];
					}
}

// Inside the shape's outline (outer) or its face (the rim's width in), in screen-square units
// centred on the cell: x already multiplied by the EFB pixel's aspect.
bool inShape(Shape shape, float maxHalfW, float inset, float x, float y)
{
	switch (shape) {
	case ROUND: {
		const float r = 30.5f - inset;
		return x * x + y * y <= r * r;
	}
	case NUB: {
		const float r = 23.0f - inset;
		return x * x + y * y <= r * r;
	}
	case SHOULDER: {  // a pill: a box with half-circle ends
		const float hh = 18.0f - inset, hw = maxHalfW - inset;
		const float cx = hw - hh;
		const float ax = fabsf(x);
		if (ax <= cx) return fabsf(y) <= hh;
		const float dx = ax - cx;
		return dx * dx + y * y <= hh * hh;
	}
	}
	return false;
}

// The glyph as row-major RGBA (64x64) into rgba.
void drawGlyph(const Glyph& g, uint8_t* rgba)
{
	float aspect = pica_efb_pixel_aspect();
	if (aspect < 0.5f) aspect = 1.0f;
	// The glyph cell covers as many EFB pixels across as down; one EFB pixel shows `aspect` times
	// wider than tall, so shapes are made in screen-square units and the image's x is scaled to them.
	const float halfW = 31.5f * aspect;  // the cell's half-width in those units
	const float pillHalfW = halfW < 36.0f ? halfW : 36.0f;
	const float rim = 3.5f;

	// The label's letters: height h (letter units times h), side by side, centred on the cell.
	const int nLetters = (int)strlen(g.label);
	const float h = g.shape == ROUND ? 21.0f : g.shape == NUB ? 15.0f : 13.5f;
	const float advance = 1.12f * h, thick = 0.26f * h;
	Strokes letters[2];
	for (int i = 0; i < nLetters && i < 2; i++) letters[i] = letterStrokes(g.label[i]);

	static const uint8_t kRim[3] = {218, 220, 226}, kFace[3] = {64, 66, 74}, kLetter[3] = {255, 255, 255};
	const float c = kCell * 0.5f;
	for (int y = 0; y < kCell; y++)
		for (int x = 0; x < kCell; x++) {
			float sum[3] = {0, 0, 0};
			int covered = 0;
			for (int sy = 0; sy < kSub; sy++)
				for (int sx = 0; sx < kSub; sx++) {
					const float px = (x + (sx + 0.5f) / kSub - c) * aspect, py = y + (sy + 0.5f) / kSub - c;
					if (!inShape(g.shape, pillHalfW, 0, px, py)) continue;
					const uint8_t* col = kRim;
					if (inShape(g.shape, pillHalfW, rim, px, py)) {
						col = kFace;
						for (int i = 0; i < nLetters && i < 2 && col != kLetter; i++) {
							const float ox = (i - (nLetters - 1) * 0.5f) * advance;
							const float lx = (px - ox) / h, ly = py / h;
							const float t2 = (thick / h) * (thick / h) * 0.25f;
							for (int k = 0; k < letters[i].n; k++)
								if (segDist2(letters[i].s[k], lx, ly) <= t2) {
									col = kLetter;
									break;
								}
						}
					}
					for (int k = 0; k < 3; k++) sum[k] += col[k];
					covered++;
				}
			uint8_t* o = &rgba[(y * kCell + x) * 4];
			for (int k = 0; k < 3; k++) o[k] = covered ? (uint8_t)(sum[k] / covered + 0.5f) : 0;
			o[3] = (uint8_t)(covered * 255 / (kSub * kSub));
		}
}

uint8_t* makeGlyph(const Glyph& g)
{
	static uint8_t rgba[kCell * kCell * 4];
	drawGlyph(g, rgba);
	uint8_t* gx = (uint8_t*)memalign(32, sizeof rgba);
	if (gx) toGxRgba8(rgba, gx);
	return gx;
}

// The font's button character to its index in kGlyphs, -1 for any other.
int glyphIndex(int chr)
{
	switch (chr & 0xFF) {
	case '@': return 0;
	case '#': return 1;
	case '+': return 2;
	case 0xA5: return 3;
	case '$': return 4;
	case '<': return 5;
	case '>': return 6;
	case '%': return 7;
	default: return -1;
	}
}

const Glyph kGlyphs[8] = {
    {ROUND, "A"}, {ROUND, "B"}, {ROUND, "X"}, {ROUND, "Y"},
    {SHOULDER, "ZL"}, {SHOULDER, "L"}, {SHOULDER, "R"}, {NUB, "C"},
};

}  // namespace

// A GX RGBA8 64x64 image to draw in place of system-font character chr, or null for the font's own
// glyph. Codes past a byte are sms-pc-port's own prompts (save states), which the 3DS has none of.
extern "C" const void* port_button_glyph(int chr)
{
	if (chr >= 0x100) return nullptr;
	const int i = glyphIndex(chr);
	if (i < 0) return nullptr;
	static uint8_t* s_img[8];
	static bool s_tried[8];
	if (!s_tried[i]) {
		s_tried[i] = true;
		s_img[i] = makeGlyph(kGlyphs[i]);
	}
	return s_img[i];
}

// autorun.txt glyph_dump (testing): every button image side by side, over grey, into a PPM at path.
extern "C" void SMS3DS_DumpButtonGlyphs(const char* path)
{
	FILE* f = fopen(path, "wb");
	if (!f) return;
	static uint8_t rgba[kCell * kCell * 4];
	static uint8_t out[kCell * kCell * 8 * 3];
	for (int i = 0; i < 8; i++) {
		drawGlyph(kGlyphs[i], rgba);
		for (int y = 0; y < kCell; y++)
			for (int x = 0; x < kCell; x++) {
				const uint8_t* p = &rgba[(y * kCell + x) * 4];
				uint8_t* o = &out[(y * kCell * 8 + i * kCell + x) * 3];
				for (int k = 0; k < 3; k++) o[k] = (uint8_t)((p[k] * p[3] + 128 * (255 - p[3])) / 255);
			}
	}
	fprintf(f, "P6 %d %d 255\n", kCell * 8, kCell);
	fwrite(out, 1, sizeof out, f);
	fclose(f);
	fprintf(stderr, "[3ds] button glyphs written to %s (glyph_dump)\n", path);
}
