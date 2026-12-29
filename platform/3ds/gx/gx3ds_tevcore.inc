// gx3ds_tevcore.inc -- the GC-TEV -> PICA translation core, shared by the game's GX back-half
// (gx3ds_backend.cpp #includes this where the block used to live, so its compiled code is
// unchanged) and the offline matprep tool (which #includes it with its own State/globals to
// bake materials exactly as the game would). Moved verbatim from gx3ds_backend.cpp; it reads the
// file-scope globals rs (State) and r_fmt, plus hashBytes/efbRowScale/tevSymCompile, which each
// including translation unit provides. Do not add unrelated code here.

enum { CH_RGB = 0, CH_A = 1 };
enum : uint8_t { SRC_PRIMARY = 0x00, SRC_TEX0 = 0x03, SRC_BUFFER = 0x0D, SRC_CONSTANT = 0x0E, SRC_PREVIOUS = 0x0F };
enum : uint8_t {
	FN_REPLACE = 0, FN_MODULATE = 1, FN_ADD = 2, FN_ADD_SIGNED = 3, FN_INTERPOLATE = 4, FN_SUBTRACT = 5,
	FN_MULTIPLY_ADD = 8
};

// A combiner input for one channel: a constant (rgb, or v[0] for alpha) or a PICA source with
// the component it reads (0-3: r, g, b, a replicated; 4: the colour as is, rgb only). mid: the
// result of the channel's first operation (PREVIOUS in its second).
struct TevSrc {
	bool k;
	int16_t v[3];
	uint8_t src, comp;
	bool inv;  // 1 - x
	bool mid;
};
static TevSrc tsConst(int r, int g, int b) {
	return TevSrc{true, {int16_t(r), int16_t(g), int16_t(b)}, 0, 0, false, false};
}
static TevSrc tsConst1(int a) { return tsConst(a, a, a); }
static TevSrc tsSrc(uint8_t src, uint8_t comp) { return TevSrc{false, {0, 0, 0}, src, comp, false, false}; }
static bool tsSame(const TevSrc& a, const TevSrc& b, int nc) {
	if (a.k != b.k || a.inv != b.inv || a.mid != b.mid) return false;
	if (a.k) {
		for (int i = 0; i < nc; i++)
			if (a.v[i] != b.v[i]) return false;
		return true;
	}
	return a.src == b.src && a.comp == b.comp;
}
static bool tsAll(const TevSrc& s, int nc, int v) {
	if (!s.k) return false;
	for (int i = 0; i < nc; i++)
		if (s.v[i] != v) return false;
	return true;
}

struct TevOp {
	uint8_t func, n, scale;
	TevSrc s[3];
};
// What one channel of a GX stage becomes: folded to a constant, or one to three PICA operations.
static const int kMaxOps = 3;
struct ChanPlan {
	bool folded;
	int16_t fv[3];
	int nops;
	TevOp op[kMaxOps];
	const char* fail;
	bool softScale;    // scale 1/2, drawn at 1
	bool softCompare;  // compare drawn as a steep ramp
};

static inline int tevLerp(int a, int b, int c) {
	int c2 = c + (c >> 7);
	return (a * (256 - c2) + b * c2 + 128) >> 8;
}

// GX stage arithmetic on constants (as genFS computes it).
static int tevFold(int a, int b, int c, int d, uint32_t bias, uint32_t sub, uint32_t scale, uint32_t clampv) {
	int r = sub ? d - tevLerp(a & 255, b & 255, c & 255) : d + tevLerp(a & 255, b & 255, c & 255);
	r += bias == 1 ? 128 : bias == 2 ? -128 : 0;
	if (scale == 1) r *= 2;
	else if (scale == 2) r *= 4;
	else if (scale == 3) r >>= 1;
	if (clampv) return r < 0 ? 0 : r > 255 ? 255 : r;
	return r < -1024 ? -1024 : r > 1023 ? 1023 : r;
}

// GX compare stage on constants: d + (a OP b ? c : 0), per genFS. mode: scale << 1 | op. The
// GR8/GR16/GR24 forms compare the colour inputs' r(, g, b); for the alpha channel those are not
// known here (nc == 1): -1.
static int tevCompareFold(const int16_t* a, const int16_t* b, int c, int d, int i, int nc, uint32_t mode,
                          uint32_t clampv) {
	bool cond;
	if (mode >= 6) {
		cond = mode == 6 ? a[i] > b[i] : a[i] == b[i];
	} else {
		if (nc == 1) return -1;
		int x = a[0] & 255, y = b[0] & 255;
		if (mode >= 2) x |= (a[1] & 255) << 8, y |= (b[1] & 255) << 8;
		if (mode >= 4) x |= (a[2] & 255) << 16, y |= (b[2] & 255) << 16;
		cond = (mode & 1) ? x == y : x > y;
	}
	int r = d + (cond ? c : 0);
	if (clampv) return r < 0 ? 0 : r > 255 ? 255 : r;
	return r < -1024 ? -1024 : r > 1023 ? 1023 : r;
}

// Scale 1/2 as an operation of its own (else drawn at 1); off for a retry when the stages run out.
static bool s_tevHalfExact = true;

static ChanPlan planChannel(TevSrc A, TevSrc B, TevSrc C, TevSrc D, int nc, uint32_t bias, uint32_t sub,
                            uint32_t scale, uint32_t clampv) {
	ChanPlan p;
	memset(&p, 0, sizeof p);
	for (TevSrc* s : {&A, &B, &C})
		if (s->k)
			for (int i = 0; i < 3; i++) s->v[i] &= 255;
	auto op = [&](uint8_t fn, std::initializer_list<TevSrc> srcs) {
		TevOp& o = p.op[p.nops++];
		o.func = fn;
		o.n = 0;
		for (const TevSrc& s : srcs) o.s[o.n++] = s;
	};
	auto failed = [&](const char* why) {
		p.fail = why;
		return p;
	};
	if (bias == 3) {  // compare: d + (a OP b ? c : 0), no scale
		const uint32_t mode = scale << 1 | sub;
		if (A.k && B.k && C.k && D.k) {
			p.folded = true;
			for (int i = 0; i < nc; i++) {
				const int r = tevCompareFold(A.v, B.v, C.v[i], D.v[i], i, nc, mode, clampv);
				if (r < 0 && nc == 1) return failed("alpha compare of colour inputs");
				p.fv[i] = int16_t(r);
			}
			return p;
		}
		// Never true (0 > x), or adding nothing: d.
		if ((!sub && tsAll(A, nc, 0)) || tsAll(C, nc, 0)) {
			if (D.k) {
				p.folded = true;
				for (int i = 0; i < nc; i++)
					p.fv[i] = int16_t(clampv ? (D.v[i] < 0 ? 0 : D.v[i] > 255 ? 255 : D.v[i]) : D.v[i]);
			} else {
				op(FN_REPLACE, {D});
			}
			return p;
		}
		// a > b ? 1 : 0 as a steep ramp, clamp(32 * (a - b)): the GR8-GR24 forms compare red
		// (the inputs are usually replicated), RGB8/A8 each component.
		if (!sub) {
			TevSrc a = A, b = B;
			for (TevSrc* x : {&a, &b}) {
				if (mode >= 6) continue;
				if (nc == 1) return failed("alpha compare of colour inputs");
				if (x->k) x->v[1] = x->v[2] = x->v[0];
				else if (x->comp == 4) x->comp = 0;
			}
			TevSrc mid = tsSrc(SRC_PREVIOUS, uint8_t(nc == 3 ? 4 : 3));
			mid.mid = true;
			op(FN_SUBTRACT, {a, b});
			p.op[0].scale = 2;
			op(FN_ADD, {mid, mid});
			p.op[1].scale = 2;
			p.softCompare = true;
			// d + c * ramp
			const bool c1 = tsAll(C, nc, 255), d0 = tsAll(D, nc, 0);
			if (c1 && !d0) op(FN_ADD, {mid, D});
			else if (!c1 && d0) op(FN_MODULATE, {mid, C});
			else if (!c1) op(FN_MULTIPLY_ADD, {mid, C, D});
			return p;
		}
		return failed("compare stage");
	}
	// Inputs the lerp ignores.
	if (tsAll(C, nc, 0)) B = tsConst1(0);
	else if (tsAll(C, nc, 255)) A = tsConst1(0);
	if (A.k && B.k && C.k && D.k) {
		p.folded = true;
		for (int i = 0; i < nc; i++) p.fv[i] = int16_t(tevFold(A.v[i], B.v[i], C.v[i], D.v[i], bias, sub, scale, clampv));
		return p;
	}
	const uint8_t outScale = scale == 1 ? 1 : scale == 2 ? 2 : 0;
	p.softScale = scale == 3;

	// lerp(a, b, c) as: nothing, X, X * Y, or a real interpolation.
	enum { LZ, LX, LXY, LERP } lf;
	TevSrc X{}, Y{};
	if (tsAll(C, nc, 0)) { lf = tsAll(A, nc, 0) ? LZ : LX; X = A; }
	else if (tsAll(C, nc, 255)) { lf = tsAll(B, nc, 0) ? LZ : LX; X = B; }
	else if (tsAll(A, nc, 0) && tsAll(B, nc, 0)) lf = LZ;
	else if (tsAll(A, nc, 0)) { lf = LXY; X = B; Y = C; }
	else if (tsAll(B, nc, 0)) { lf = LXY; X = A; Y = C; Y.inv = !Y.inv; }
	else if (tsSame(A, B, nc)) { lf = LX; X = A; }
	else lf = LERP;
	auto kval = [](const TevSrc& s, int i) { return s.inv ? 255 - s.v[i] : s.v[i]; };

	// A constant added to d +/- lerp, per component: the bias, and parts of the lerp below.
	int off[3];
	for (int i = 0; i < 3; i++) off[i] = i < nc ? (bias == 1 ? 128 : bias == 2 ? -128 : 0) : 0;
	if (D.k && lf == LERP && A.k && B.k) {
		// d +/- lerp(a, b, c) with constant a, b, d: lerp(d +/- a, d +/- b, c), when both fit.
		TevSrc A2 = A, B2 = B;
		bool fits = true;
		for (int i = 0; i < nc; i++) {
			const int dv = D.v[i] + off[i];
			const int a = sub ? dv - A.v[i] : dv + A.v[i], b = sub ? dv - B.v[i] : dv + B.v[i];
			fits &= a >= 0 && a <= 255 && b >= 0 && b <= 255;
			A2.v[i] = int16_t(a);
			B2.v[i] = int16_t(b);
		}
		if (fits) {
			A = A2;
			B = B2;
			D = tsConst1(0);
			memset(off, 0, sizeof off);
			sub = 0;
		}
	}
	if (lf == LERP && C.k && (A.k || B.k)) {
		// A constant c and one constant end: x * y plus a constant.
		for (int i = 0; i < nc; i++) {
			const int k = B.k ? tevLerp(0, B.v[i], C.v[i]) : tevLerp(A.v[i], 0, C.v[i]);
			off[i] += sub ? -k : k;
		}
		if (B.k) {
			X = A;
			Y = C;
			Y.inv = true;
		} else {
			X = B;
			Y = C;
		}
		lf = LXY;
	}
	if (lf == LXY && X.k && Y.k) {  // a constant product
		TevSrc K = tsConst1(0);
		for (int i = 0; i < nc; i++) K.v[i] = int16_t(tevLerp(0, kval(X, i), kval(Y, i)));
		lf = LX;
		X = K;
	}
	if (lf == LXY) {  // a product with 1: the other factor
		auto one = [&](const TevSrc& s) {
			if (!s.k) return false;
			for (int i = 0; i < nc; i++)
				if (kval(s, i) != 255) return false;
			return true;
		};
		if (one(X)) {
			lf = LX;
			X = Y;
		} else if (one(Y)) {
			lf = LX;
		}
	}
	if (lf == LX && X.k && !D.k) {  // a constant lerp joins the constant
		for (int i = 0; i < nc; i++) off[i] += sub ? -X.v[i] : X.v[i];
		lf = LZ;
	}

	TevSrc mid = tsSrc(SRC_PREVIOUS, uint8_t(nc == 3 ? 4 : 3));
	mid.mid = true;
	// The lerp alone, as one operation (for LXY and LERP).
	auto lerpOp = [&] {
		if (lf == LXY) op(FN_MODULATE, {X, Y});
		else op(FN_INTERPOLATE, {B, A, C});
	};
	auto fold0 = [&] {
		p.folded = true;
		memset(p.fv, 0, sizeof p.fv);
	};
	auto finish = [&]() -> ChanPlan {
		if (p.nops) p.op[p.nops - 1].scale = outScale;
		if (p.softScale && s_tevHalfExact && p.nops && p.nops < kMaxOps) {  // scale 1/2: x * 1/2
			op(FN_MODULATE, {mid, tsConst1(128)});
			p.softScale = false;
		}
		// Constants under 1 - x are folded.
		for (int k = 0; k < p.nops; k++)
			for (int j = 0; j < p.op[k].n; j++) {
				TevSrc& s = p.op[k].s[j];
				if (s.k && s.inv) {
					for (int i = 0; i < 3; i++) s.v[i] = int16_t(255 - s.v[i]);
					s.inv = false;
				}
			}
		return p;
	};

	if (D.k && !sub && lf != LZ) {  // lerp + k, k of mixed sign within +/-1/2: lerp + (k + 1/2) - 1/2
		bool neg = false, pos = false, fits = true;
		TevSrc K = tsConst1(0);
		for (int i = 0; i < nc; i++) {
			const int v = D.v[i] + off[i];
			neg |= v < 0;
			pos |= v > 0;
			fits &= v >= -128 && v <= 127;
			K.v[i] = int16_t(v + 128);
		}
		if (neg && pos && fits) {
			if (lf == LX) op(FN_ADD_SIGNED, {X, K});
			else {
				lerpOp();
				op(FN_ADD_SIGNED, {mid, K});
			}
			return finish();
		}
		if (neg && pos) {  // past +/-1/2: the positive part added, then the negative part taken off
			TevSrc KP = tsConst1(0), KN = tsConst1(0);
			for (int i = 0; i < nc; i++) {
				const int v = D.v[i] + off[i];
				KP.v[i] = int16_t(v > 0 ? (v > 255 ? 255 : v) : 0);
				KN.v[i] = int16_t(v < 0 ? (v < -255 ? 255 : -v) : 0);
			}
			if (lf == LX) op(FN_ADD, {X, KP});
			else {
				lerpOp();
				op(FN_ADD, {mid, KP});
			}
			op(FN_SUBTRACT, {mid, KN});
			return finish();
		}
	}
	if (D.k) {  // the constant joins a constant d
		bool neg = false, pos = false, over = false;
		for (int i = 0; i < nc; i++) {
			int v = D.v[i] + off[i];
			D.v[i] = int16_t(v > 255 ? 255 : v);
			if (v < 0) neg = true;
			if (v > 0) pos = true;
			if (v > 255) over = true;
			off[i] = 0;
		}
		if (over && sub) return failed("constant d over 1 minus x");
		if (neg) {  // lerp - k
			if (pos || sub) return failed("constant d of mixed sign");
			TevSrc K = D;
			for (int i = 0; i < nc; i++) K.v[i] = int16_t(-K.v[i]);
			if (lf == LZ) fold0();
			else if (lf == LX) op(FN_SUBTRACT, {X, K});
			else {
				lerpOp();
				op(FN_SUBTRACT, {mid, K});
			}
			return finish();
		}
	}
	if (!sub && lf == LERP && A.k && B.k && !D.k && !D.mid && D.src == SRC_PREVIOUS) {
		// d + lerp(ka, kb, c) + k with d in PREVIOUS: d + ka * (1 - c), + kb * c, + k; d is read
		// first (before an operation overwrites it), one constant per operation.
		bool kp = false, kn = false;
		for (int i = 0; i < nc; i++) kp |= off[i] > 0, kn |= off[i] < 0;
		if (!(kp && kn)) {
			TevSrc ci = C;
			ci.inv = !ci.inv;
			op(FN_MULTIPLY_ADD, {ci, A, D});
			op(FN_MULTIPLY_ADD, {C, B, mid});
			if (kp || kn) {
				TevSrc K = tsConst1(0);
				for (int i = 0; i < nc; i++) K.v[i] = int16_t(off[i] < 0 ? -off[i] : off[i]);
				op(kp ? FN_ADD : FN_SUBTRACT, {mid, K});
			}
			return finish();
		}
	}
	const bool dz = tsAll(D, nc, 0);
	bool offPos = false, offNeg = false, offHalf = true;
	for (int i = 0; i < nc; i++) {
		offPos |= off[i] > 0;
		offNeg |= off[i] < 0;
		offHalf &= off[i] == off[0];
	}
	if (offPos || offNeg) {  // a varying d and a constant
		if (lf == LZ && offPos && offNeg) {  // d + k, k of mixed sign: d + (k + 1/2) - 1/2
			TevSrc K = tsConst1(0);
			for (int i = 0; i < nc; i++) {
				const int v = off[i] + 128;
				if (v < 0 || v > 255) return failed("constant of mixed sign with a varying d");
				K.v[i] = int16_t(v);
			}
			op(FN_ADD_SIGNED, {D, K});
			return finish();
		}
		if (offPos && offNeg) return failed("constant of mixed sign with a varying d");
		offHalf &= off[0] == 128 || off[0] == -128;
		TevSrc K = tsConst1(0);
		for (int i = 0; i < nc; i++) K.v[i] = int16_t(off[i] < 0 ? -off[i] : off[i]);
		const uint8_t addK = offPos ? FN_ADD : FN_SUBTRACT;
		if (lf == LZ) {
			op(addK, {D, K});
		} else if (offHalf && !sub && offNeg) {  // d + lerp - 1/2
			if (lf == LX) op(FN_ADD_SIGNED, {X, D});
			else {
				lerpOp();
				op(FN_ADD_SIGNED, {mid, D});
			}
		} else if (offHalf && sub && offPos) {  // d - lerp + 1/2 ~ d + (1 - lerp) - 1/2
			if (lf == LX) {
				TevSrc nx = X;
				nx.inv = !nx.inv;
				op(FN_ADD_SIGNED, {D, nx});
			} else {
				lerpOp();
				TevSrc nm = mid;
				nm.inv = true;
				op(FN_ADD_SIGNED, {D, nm});
			}
		} else if (!sub && lf == LXY) {  // d + x * y, then the constant
			op(FN_MULTIPLY_ADD, {X, Y, D});
			op(addK, {mid, K});
		} else if (lf == LX) {  // d +/- x, then the constant
			op(sub ? FN_SUBTRACT : FN_ADD, sub ? std::initializer_list<TevSrc>{D, X} : std::initializer_list<TevSrc>{X, D});
			op(addK, {mid, K});
		} else {
			return failed("bias with a varying d");
		}
		return finish();
	}
	if (!sub) {
		switch (lf) {
		case LZ: if (dz) fold0(); else op(FN_REPLACE, {D}); break;
		case LX: if (dz) op(FN_REPLACE, {X}); else op(FN_ADD, {X, D}); break;
		case LXY: if (dz) op(FN_MODULATE, {X, Y}); else op(FN_MULTIPLY_ADD, {X, Y, D}); break;
		case LERP:
			op(FN_INTERPOLATE, {B, A, C});
			if (!dz) op(FN_ADD, {mid, D});
			break;
		}
	} else {
		switch (lf) {
		case LZ: if (dz) fold0(); else op(FN_REPLACE, {D}); break;
		case LX: if (dz) fold0(); else op(FN_SUBTRACT, {D, X}); break;
		case LXY:
		case LERP:
			if (dz) {
				fold0();
				break;
			}
			lerpOp();
			op(FN_SUBTRACT, {D, mid});
			break;
		}
	}
	return finish();
}

// Logs each distinct unsupported TEV pattern once.
static void tevLogOnce(const char* why, uint32_t stage, uint32_t nStages, uint32_t ce, uint32_t ae) {
	if (!s_verbose) return;
	static std::vector<uint64_t> seen;
	uint64_t key = (uint64_t(uintptr_t(why)) << 32) ^ (uint64_t(ce) << 8) ^ (uint64_t(ae) << 24) ^ stage;
	for (uint64_t k : seen)
		if (k == key) return;
	if (seen.size() >= 256) return;
	seen.push_back(key);
	fprintf(stderr, "[tev] %s: stage %u of %u, colour env %06x, alpha env %06x\n", why, stage, nStages, ce, ae);
}

// The GX TEV state of the draw, decoded. Textures are (map, coordinate) pairs; PICA texture
// units are given to the pairs the translation samples (unitPair).
static const int kMaxPairs = 8;
struct TevSetup {
	uint32_t numStages;
	uint32_t colorEnv[16], alphaEnv[16], order[16], ksel[16], swap[4];
	int stagePair[16];  // texture pair each stage samples (-1: none)
	uint8_t srcStage[16];  // the GX stage each came from (its indirect command, BP 0x10 + it): thpPrefixToTexture renumbers them
	int nPairs;
	int pairMap[kMaxPairs], pairCoord[kMaxPairs];
	int rasRgbChan, rasAChan;  // colour channels the vertex colour's rgb and alpha carry (0, 1)
	bool rgbVarying[2], aVarying[2];  // channel colour / alpha differs per vertex (vertex colour or lighting)
	int16_t rasConst[2][4];  // otherwise: its colour (material register)
	bool chanSpec[2];        // channel colour is specular lighting (attenuation function spec)
	int16_t pairConst[kMaxPairs][4];  // a pair read as a constant (pairWhite): its rgba (white, or its average)
	uint32_t pairTexels[kMaxPairs];   // texture size of each pair (0: none or an EFB copy)
	uint8_t pairFmt[kMaxPairs];       // its GX texture format
	uint8_t pairMinA[kMaxPairs];      // its lowest texel alpha (0: none, or not known)
	int nUnits;              // set by the translation
	int unitPair[PICA_MAX_TEX];
	int16_t symErrOld, symErrNew;  // tevSymImprove's checks (-1: none): the translation's error, the compiled one's
	bool symUsed;                  // the compiled one drawn
	bool movieGate;                // thpPrefixToTexture: a movie with stages after it (Delfino Plaza's warp gates)
};

static void readTev(TevSetup& t) {
	memset(&t, 0, sizeof t);
	t.symErrOld = t.symErrNew = -1;
	t.numStages = ((rs.bp[BP_GENMODE] >> 10) & 15) + 1;
	for (int p = 0; p < kMaxPairs; p++)
		for (int i = 0; i < 4; i++) t.pairConst[p][i] = 255;
	for (uint32_t s = 0; s < t.numStages; s++) {
		t.srcStage[s] = uint8_t(s);
		t.colorEnv[s] = rs.bp[BP_TEV_COLOR_ENV + 2 * s] & 0xFFFFFF;
		t.alphaEnv[s] = rs.bp[BP_TEV_COLOR_ENV + 2 * s + 1] & 0xFFFFFF;
		t.order[s] = (rs.bp[BP_TREF + (s >> 1)] >> ((s & 1) * 12)) & 0x3FF;
		const uint32_t ks = rs.bp[BP_TEV_KSEL + (s >> 1)];
		t.ksel[s] = (s & 1) ? ((ks >> 14) & 0x3FF) : ((ks >> 4) & 0x3FF);
	}
	for (int i = 0; i < 4; i++)
		t.swap[i] = (rs.bp[BP_TEV_KSEL + 2 * i] & 15) | (rs.bp[BP_TEV_KSEL + 2 * i + 1] & 15) << 4;
	// Colour channels: per-vertex, or one material colour for the draw.
	for (int c = 0; c < 2; c++) {
		const uint32_t cctrl = rs.xfReg[XFR_COLOR0CTRL + c], actrl = rs.xfReg[XFR_ALPHA0CTRL + c], mat = rs.xfReg[XFR_MAT0 + c];
		const bool hasClr = (r_fmt & (VF_CLR0 << c)) != 0, hasNrm = (r_fmt & VF_NRM) != 0;
		t.rgbVarying[c] = ((cctrl & 1) && hasClr) || (((cctrl >> 1) & 1) && hasNrm);
		t.aVarying[c] = ((actrl & 1) && hasClr) || (((actrl >> 1) & 1) && hasNrm);
		t.chanSpec[c] = ((cctrl >> 1) & 1) && hasNrm && ((cctrl >> 9) & 3) == 1;
		t.rasConst[c][0] = int16_t(mat >> 24);
		t.rasConst[c][1] = int16_t((mat >> 16) & 0xFF);
		t.rasConst[c][2] = int16_t((mat >> 8) & 0xFF);
		t.rasConst[c][3] = int16_t(mat & 0xFF);
	}
	bool needRgb[2] = {false, false}, needA[2] = {false, false};
	for (uint32_t s = 0; s < t.numStages; s++) {
		const uint32_t ord = t.order[s], map = ord & 7, coord = (ord >> 3) & 7, chan = (ord >> 7) & 7;
		t.stagePair[s] = -1;
		if ((ord >> 6) & 1) {
			int p = 0;
			while (p < t.nPairs && (t.pairMap[p] != int(map) || t.pairCoord[p] != int(coord))) p++;
			if (p == t.nPairs && p == kMaxPairs) {
				p = -1;  // more pairs than tracked: the stage reads white
			} else if (p == t.nPairs) {
				t.pairMap[p] = int(map);
				t.pairCoord[p] = int(coord);
				t.nPairs++;
			}
			t.stagePair[s] = p;
		}
		// Which parts (rgb, alpha) of which channel the stage reads, through its swap table.
		if (chan <= 1) {
			const uint32_t ce = t.colorEnv[s], ae = t.alphaEnv[s], sw = t.swap[ae & 3];
			auto part = [&](uint32_t comp) { (comp == 3 ? needA : needRgb)[chan] = true; };
			for (int i = 0; i < 4; i++) {
				uint32_t c = (ce >> (4 * i)) & 15, a = (ae >> (4 + 3 * i)) & 7;
				if (c == 10)
					for (int k = 0; k < 3; k++) part((sw >> (2 * k)) & 3);
				if (c == 11 || a == 5) part((sw >> 6) & 3);
			}
		}
	}
	// The vertex colour carries the rgb of a channel whose rgb is read (one that varies per vertex
	// first), and the alpha of one whose alpha is read.
	auto pick = [](const bool need[2], const bool varying[2]) {
		for (int c = 0; c < 2; c++)
			if (need[c] && varying[c]) return c;
		return need[1] && !need[0] ? 1 : 0;
	};
	t.rasRgbChan = pick(needRgb, t.rgbVarying);
	t.rasAChan = pick(needA, t.aVarying);
}

// GX registers PREV, C0-C2 by channel: where the value lives.
enum : uint8_t { LOC_CONST, LOC_PREV, LOC_BUF, LOC_LOST };
struct TevLoc {
	uint8_t kind;
	int16_t v[3];  // LOC_CONST: rgb, or v[0] for alpha
};

static inline int sext11(uint32_t v) { return int(v << 21) >> 21; }
// TEV register r (0 PREV, 1-3 C0-C2) component comp (0-2: r, g, b; 3: a), as signed 11 bits.
static inline int tevRegComp(int r, int comp) {
	const uint32_t ra = rs.bp[BP_TEV_REG + 2 * r], bg = rs.bp[BP_TEV_REG + 2 * r + 1];
	return sext11(comp == 0 ? ra & 0x7FF : comp == 1 ? (bg >> 12) & 0x7FF : comp == 2 ? bg & 0x7FF : (ra >> 12) & 0x7FF);
}

static inline uint8_t clampByte(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

// The channel (CH_RGB, CH_A) of PREVIOUS / the buffer a source reads.
static inline int srcChannel(const TevSrc& s) { return s.comp == 3 ? CH_A : CH_RGB; }

// A texture pair as a combiner source until it gets a texture unit.
enum : uint8_t { SRC_PAIR = 0x10 };

// Translates the TEV setup into st's combiner stages and gives texture units to the pairs it
// samples (t.nUnits, t.unitPair). pairWhite[p]: pair p has no texture (reads as white).
// Returns false (and logs) when the setup cannot be expressed.
static bool translateTev(TevSetup& t, const bool pairWhite[kMaxPairs], PicaState& st) {
	const uint32_t N = t.numStages;
	t.nUnits = 0;
	int unitOfPair[kMaxPairs];
	for (int i = 0; i < kMaxPairs; i++) unitOfPair[i] = -1;
	// Copies (a register moved unchanged into another) are propagated: later stages read the
	// original while it holds, so the copy is often dead (and dropped below).
	uint32_t CE[16], AE[16];
	{
		int al[2][4] = {{0, 1, 2, 3}, {0, 1, 2, 3}};  // per channel: the register each one equals
		for (uint32_t s = 0; s < N; s++) {
			uint32_t ce = t.colorEnv[s], ae = t.alphaEnv[s];
			for (int i = 0; i < 4; i++) {
				const uint32_t c = (ce >> (4 * i)) & 15, a = (ae >> (4 + 3 * i)) & 7;
				if (c < 8) ce = (ce & ~(15u << (4 * i))) | uint32_t(al[c & 1][c >> 1] * 2 + (c & 1)) << (4 * i);
				if (a < 4) ae = (ae & ~(7u << (4 + 3 * i))) | uint32_t(al[CH_A][a]) << (4 + 3 * i);
			}
			CE[s] = ce;
			AE[s] = ae;
			// A copy: no lerp, no bias or scale, d a register's colour / alpha.
			const bool cCopy = ((ce >> 4) & 0xFFF) == 0xFFF && (ce & 15) < 8 && !(ce & 1) && ((ce >> 16) & 3) == 0 &&
			                   ((ce >> 20) & 3) == 0;
			const bool aCopy = ((ae >> 7) & 0x1FF) == 0x1FF && ((ae >> 4) & 7) < 4 && ((ae >> 16) & 3) == 0 &&
			                   ((ae >> 20) & 3) == 0;
			const int dst[2] = {int((ce >> 22) & 3), int((ae >> 22) & 3)};
			const int from[2] = {cCopy ? int((ce & 15) >> 1) : dst[0], aCopy ? int((ae >> 4) & 7) : dst[1]};
			for (int ch = 0; ch < 2; ch++) {
				for (int x = 0; x < 4; x++)
					if (al[ch][x] == dst[ch]) al[ch][x] = x;
				al[ch][dst[ch]] = from[ch];
			}
		}
	}
	// Liveness: bit 2 * reg + channel, live after each stage.
	uint8_t liveAfter[16];
	{
		uint8_t live = uint8_t(1u << (2 * ((CE[N - 1] >> 22) & 3) + CH_RGB) |
		                       1u << (2 * ((AE[N - 1] >> 22) & 3) + CH_A));
		for (int s = int(N) - 1; s >= 0; s--) {
			liveAfter[s] = live;
			const uint32_t ce = CE[s], ae = AE[s];
			live &= uint8_t(~(1u << (2 * ((ce >> 22) & 3) + CH_RGB)));
			live &= uint8_t(~(1u << (2 * ((ae >> 22) & 3) + CH_A)));
			for (int i = 0; i < 4; i++) {
				uint32_t c = (ce >> (4 * i)) & 15, a = (ae >> (4 + 3 * i)) & 7;
				if (c < 8) live |= uint8_t(1u << (2 * (c >> 1) + (c & 1)));
				if (a < 4) live |= uint8_t(1u << (2 * a + CH_A));
			}
		}
	}
	// Values read whole later: bit 2 * reg + channel, after each stage, read as some stage's d
	// before being overwritten. Inputs a, b, c take a value's low 8 bits, as does the output.
	uint8_t dReadAfter[16];
	{
		uint8_t rd = 0;
		for (int s = int(N) - 1; s >= 0; s--) {
			dReadAfter[s] = rd;
			const uint32_t ce = CE[s], ae = AE[s], dc = ce & 15, da = (ae >> 4) & 7;
			rd &= uint8_t(~(1u << (2 * ((ce >> 22) & 3) + CH_RGB)));
			rd &= uint8_t(~(1u << (2 * ((ae >> 22) & 3) + CH_A)));
			if (dc < 8) rd |= uint8_t(1u << (2 * (dc >> 1) + (dc & 1)));
			if (da < 4) rd |= uint8_t(1u << (2 * da + CH_A));
		}
	}

	TevLoc loc[4][2];
	for (int r = 0; r < 4; r++) {
		const uint32_t ra = rs.bp[BP_TEV_REG + 2 * r], bg = rs.bp[BP_TEV_REG + 2 * r + 1];
		loc[r][CH_RGB] = TevLoc{LOC_CONST, {int16_t(sext11(ra & 0x7FF)), int16_t(sext11((bg >> 12) & 0x7FF)),
		                                    int16_t(sext11(bg & 0x7FF))}};
		loc[r][CH_A] = TevLoc{LOC_CONST, {int16_t(sext11((ra >> 12) & 0x7FF)), 0, 0}};
	}
	int prevOcc[2] = {-1, -1}, bufOcc[2] = {-1, -1};
	// The buffer's initial colour as a constant: set, its value, and whether a value was saved
	// over it.
	bool bufColorSet[2] = {false, false}, bufTouched[2] = {false, false};
	TevSrc bufColor[2];
	int n = 0;  // PICA stages emitted
	int curTex = -1;  // texture pair `tex` holds (-1: white), as genFS keeps it between stages
	static const int k8[8] = {255, 223, 191, 159, 127, 95, 63, 31};
	static const int nc[2] = {3, 1};

	for (uint32_t s = 0; s < N; s++) {
		const uint32_t ce = CE[s], ae = AE[s], ord = t.order[s];
		const uint32_t chan = (ord >> 7) & 7;
		const uint32_t rasSwap = t.swap[ae & 3], texSwap = t.swap[(ae >> 2) & 3];
		if (t.stagePair[s] >= 0) curTex = t.stagePair[s];
		const char* softFail = nullptr;

		// konst
		const uint32_t kc = t.ksel[s] & 31, ka = (t.ksel[s] >> 5) & 31;
		auto kreg = [](uint32_t i, int comp) {  // comp 0-3: r, g, b, a
			const uint32_t ra = rs.kreg[2 * i], bg = rs.kreg[2 * i + 1];
			return int(comp == 0 ? ra & 0xFF : comp == 1 ? (bg >> 12) & 0xFF : comp == 2 ? bg & 0xFF : (ra >> 12) & 0xFF);
		};
		TevSrc konstC, konstA;
		if (kc < 8) konstC = tsConst1(k8[kc]);
		else if (kc >= 12 && kc < 16) konstC = tsConst(kreg(kc - 12, 0), kreg(kc - 12, 1), kreg(kc - 12, 2));
		else if (kc >= 16) konstC = tsConst1(kreg(kc & 3, int((kc - 16) >> 2)));
		else konstC = tsConst1(255);
		if (ka < 8) konstA = tsConst1(k8[ka]);
		else if (ka >= 16) konstA = tsConst1(kreg(ka & 3, int((ka - 16) >> 2)));
		else konstA = tsConst1(255);

		// A texture or vertex colour input through a swap table. comp: 4 colour, 3 alpha.
		auto swapped = [&](uint8_t src, uint32_t swap, int comp) -> TevSrc {
			const int sr = swap & 3, sg = (swap >> 2) & 3, sb = (swap >> 4) & 3, sa = (swap >> 6) & 3;
			if (comp == 3) return tsSrc(src, uint8_t(sa));
			if (sr == 0 && sg == 1 && sb == 2) return tsSrc(src, 4);
			if (sr == sg && sg == sb) return tsSrc(src, uint8_t(sr));
			softFail = "swap table permutes colour";
			return tsSrc(src, 4);
		};
		auto texIn = [&](int comp) -> TevSrc {
			if (curTex < 0) return tsConst1(255);
			if (pairWhite[curTex]) {  // read as a constant, through the swap table
				const int16_t* k = t.pairConst[curTex];
				if (comp == 3) return tsConst1(k[(texSwap >> 6) & 3]);
				return tsConst(k[texSwap & 3], k[(texSwap >> 2) & 3], k[(texSwap >> 4) & 3]);
			}
			return swapped(uint8_t(SRC_PAIR + curTex), texSwap, comp);
		};
		auto rasIn = [&](int comp) -> TevSrc {
			if (chan > 1) {
				if (chan != 7) softFail = "bump alpha (indirect) colour";
				return tsConst1(0);
			}
			// The components read; each comes from the vertex colour (when it carries that part of
			// this channel) or is constant for the draw.
			const int sr = rasSwap & 3, sg = (rasSwap >> 2) & 3, sb = (rasSwap >> 4) & 3, sa = (rasSwap >> 6) & 3;
			const int* cs = comp == 3 ? &sa : nullptr;
			const int rgbc[3] = {sr, sg, sb};
			bool fromVtx = false, isConst = true;
			for (int k = 0; k < (comp == 3 ? 1 : 3); k++) {
				const int c = cs ? *cs : rgbc[k];
				const bool alphaPart = c == 3;
				const bool carried = alphaPart ? int(chan) == t.rasAChan : int(chan) == t.rasRgbChan;
				const bool varying = alphaPart ? t.aVarying[chan] : t.rgbVarying[chan];
				if (carried) fromVtx = true;
				if (carried || varying) isConst = false;
			}
			if (isConst) {
				const int16_t* c = t.rasConst[chan];
				return comp == 3 ? tsConst1(c[sa]) : tsConst(c[sr], c[sg], c[sb]);
			}
			// A specular channel the vertex colour does not carry: black, as it is away from
			// highlights (the other channel's colour would light the model up).
			if (!fromVtx && comp != 3 && t.chanSpec[chan]) return tsConst1(0);
			if (!fromVtx) softFail = "stages read both colour channels";
			return swapped(SRC_PRIMARY, rasSwap, comp);
		};
		bool lost = false;
		// Register reg's channel ch, read as comp (4: colour, 3: alpha replicated).
		auto regIn = [&](int reg, int ch, int comp) -> TevSrc {
			const TevLoc& l = loc[reg][ch];
			switch (l.kind) {
			case LOC_CONST: return ch == CH_A ? tsConst1(l.v[0]) : tsConst(l.v[0], l.v[1], l.v[2]);
			case LOC_PREV: return tsSrc(SRC_PREVIOUS, uint8_t(comp));
			case LOC_BUF: return tsSrc(SRC_BUFFER, uint8_t(comp));
			default: lost = true; return tsConst1(0);
			}
		};
		auto colorIn = [&](uint32_t c) -> TevSrc {
			if (c < 8) return regIn(int(c >> 1), (c & 1) ? CH_A : CH_RGB, (c & 1) ? 3 : 4);
			switch (c) {
			case 8: return texIn(4);
			case 9: return texIn(3);
			case 10: return rasIn(4);
			case 11: return rasIn(3);
			case 12: return tsConst1(255);
			case 13: return tsConst1(128);
			case 14: return konstC;
			default: return tsConst1(0);
			}
		};
		auto alphaIn = [&](uint32_t a) -> TevSrc {
			if (a < 4) return regIn(int(a), CH_A, 3);
			switch (a) {
			case 4: return texIn(3);
			case 5: return rasIn(3);
			case 6: return konstA;
			default: return tsConst1(0);
			}
		};

		// (255 + lerp) * 2, unclamped, read only through its low 8 bits: on the console 510 + 2 lerp
		// wraps to 2 lerp - 2, which water surfaces rely on (the file select's sea and Bianco Hills'
		// river compute their alpha as (1 + a) * 2 for 2a). PICA stages clamp it to 1, which washes
		// the water out white; drawn as 2 lerp (exact for lerp 1-128). The same at scale 1, 255 +
		// lerp wrapping to lerp - 1, is how FLUDD's tank gets its half alpha (drawn as lerp, for
		// lerp 1-255; opaque before). d: the stage's d input.
		auto rasIs255 = [&](int comp) {  // the vertex colour input is 255 for the whole draw
			if (chan > 1) return false;
			const int sw[4] = {int(rasSwap & 3), int((rasSwap >> 2) & 3), int((rasSwap >> 4) & 3), int((rasSwap >> 6) & 3)};
			for (int k = comp == 3 ? 3 : 0; k < (comp == 3 ? 4 : 3); k++) {
				const int c = sw[k];
				if ((c == 3 ? t.aVarying[chan] : t.rgbVarying[chan]) || t.rasConst[chan][c] != 255) return false;
			}
			return true;
		};
		auto wrapD = [&](uint32_t env, int ch, TevSrc d) {
			const uint32_t dArg = ch == CH_A ? (env >> 4) & 7 : env & 15;
			const uint32_t mode = env >> 16 & 0x3F;  // bias, subtract, clamp, scale: only 0 and scale 2
			if ((mode != 0x10 && mode != 0) || (dReadAfter[s] >> (2 * ((env >> 22) & 3) + ch) & 1)) return d;
			if (mode == 0) {  // a lerp that is always 0 leaves 255 unwrapped (a plain pass of d)
				const int n = ch == CH_A ? 1 : 3;
				const TevSrc a = ch == CH_A ? alphaIn((env >> 13) & 7) : colorIn((env >> 12) & 15);
				const TevSrc b = ch == CH_A ? alphaIn((env >> 10) & 7) : colorIn((env >> 8) & 15);
				const TevSrc c = ch == CH_A ? alphaIn((env >> 7) & 7) : colorIn((env >> 4) & 15);
				if ((tsAll(a, n, 0) && (tsAll(b, n, 0) || tsAll(c, n, 0))) || (tsAll(b, n, 0) && tsAll(c, n, 255)))
					return d;
			}
			const bool is255 = tsAll(d, ch == CH_A ? 1 : 3, 255) ||
			                   (ch == CH_A ? dArg == 5 && rasIs255(3) : (dArg == 10 && rasIs255(4)) || (dArg == 11 && rasIs255(3)));
			if (!is255) return d;
			tevLogOnce(mode ? "(255 + x) * 2 wraps: drawn as 2x" : "255 + x wraps: drawn as x", s, N, ce, ae);
			return tsConst1(0);
		};

		// A channel whose result nothing reads is not computed.
		const bool dead[2] = {!(liveAfter[s] >> (2 * ((ce >> 22) & 3) + CH_RGB) & 1),
		                      !(liveAfter[s] >> (2 * ((ae >> 22) & 3) + CH_A) & 1)};
		ChanPlan plan[2];
		memset(plan, 0, sizeof plan);
		if (!dead[CH_RGB])
			plan[CH_RGB] = planChannel(colorIn((ce >> 12) & 15), colorIn((ce >> 8) & 15), colorIn((ce >> 4) & 15),
		                           wrapD(ce, CH_RGB, colorIn(ce & 15)), 3, (ce >> 16) & 3, (ce >> 18) & 1, (ce >> 20) & 3,
		                           (ce >> 19) & 1);
		if (!dead[CH_A] && ((ae >> 16) & 3) == 3 && ((ae >> 20) & 3) < 3) {
			// An alpha compare in the R8 / GR16 / BGR24 modes compares the colour inputs a and b
			// (here by their red): as the A8 mode on those.
			TevSrc ca = colorIn((ce >> 12) & 15), cb = colorIn((ce >> 8) & 15);
			for (TevSrc* x : {&ca, &cb})
				if (!x->k && x->comp == 4) x->comp = 0;
			plan[CH_A] = planChannel(ca, cb, alphaIn((ae >> 7) & 7), alphaIn((ae >> 4) & 7), 1, 3, (ae >> 18) & 1, 3,
			                         (ae >> 19) & 1);
		} else if (!dead[CH_A]) {
			plan[CH_A] = planChannel(alphaIn((ae >> 13) & 7), alphaIn((ae >> 10) & 7), alphaIn((ae >> 7) & 7),
			                         wrapD(ae, CH_A, alphaIn((ae >> 4) & 7)), 1, (ae >> 16) & 3, (ae >> 18) & 1,
			                         (ae >> 20) & 3, (ae >> 19) & 1);
		}
		if (lost) {
			tevLogOnce("register value lost (no room in the combiner buffer)", s, N, ce, ae);
			return false;
		}
		for (int ch = 0; ch < 2; ch++) {
			if (plan[ch].fail) {
				tevLogOnce(plan[ch].fail, s, N, ce, ae);
				return false;
			}
			if (plan[ch].softScale) tevLogOnce("scale 1/2 (drawn at 1)", s, N, ce, ae);
			if (plan[ch].softCompare) tevLogOnce("compare drawn as a ramp", s, N, ce, ae);
		}
		if (softFail) tevLogOnce(softFail, s, N, ce, ae);

		// An operation with two different constants reads one from the combiner buffer's initial
		// colour while the buffer holds it (from PICA stage 1, until a value is saved there), or
		// else loads one into PREVIOUS first: a one-op channel becomes two.
		bool noSave[2] = {false, false};
		for (int ch = 0; ch < 2; ch++) {
			ChanPlan& p = plan[ch];
			for (int k = 0; k < p.nops; k++) {
				TevSrc ks[3];
				int nk = 0;
				for (int j = 0; j < p.op[k].n; j++) {
					if (!p.op[k].s[j].k) continue;
					bool dup = false;
					for (int i = 0; i < nk; i++) dup |= tsSame(ks[i], p.op[k].s[j], nc[ch]);
					if (!dup) ks[nk++] = p.op[k].s[j];
				}
				if (nk < 2) continue;
				// Not while this stage needs the buffer to keep the register in PREVIOUS.
				const int dch = int(ch == CH_RGB ? (ce >> 22) & 3 : (ae >> 22) & 3), po = prevOcc[ch];
				const bool needSave = po >= 0 && dch != po && (liveAfter[s] >> (2 * po + ch) & 1);
				if (nk == 2 && n >= 1 && !bufTouched[ch] && !needSave &&
				    (!bufColorSet[ch] || tsSame(bufColor[ch], ks[0], nc[ch]))) {
					TevSrc b = tsSrc(SRC_BUFFER, uint8_t(ch == CH_RGB ? 4 : 3));
					for (int j = 0; j < p.op[k].n; j++)
						if (p.op[k].s[j].k && tsSame(p.op[k].s[j], ks[0], nc[ch])) p.op[k].s[j] = b;
					bufColor[ch] = ks[0];
					bufColorSet[ch] = true;
					noSave[ch] = true;
					continue;
				}
				if (nk > 2 || k != 0 || p.nops >= kMaxOps) {
					tevLogOnce("too many constants in one stage", s, N, ce, ae);
					return false;
				}
				TevSrc mid = tsSrc(SRC_PREVIOUS, uint8_t(ch == CH_RGB ? 4 : 3));
				mid.mid = true;
				TevOp main = p.op[0];
				for (int j = 0; j < main.n; j++)
					if (main.s[j].k && tsSame(main.s[j], ks[0], nc[ch])) main.s[j] = mid;
				for (int i = p.nops; i > 1; i--) p.op[i] = p.op[i - 1];
				p.op[0] = TevOp{FN_REPLACE, 1, 0, {ks[0]}};
				p.op[1] = main;
				p.nops++;
				break;
			}
		}

		const int dest[2] = {int((ce >> 22) & 3), int((ae >> 22) & 3)};
		// A register copied onto itself (it is in PREVIOUS already) needs no PICA stage, nor does
		// a copy of the register in PREVIOUS that is not read afterwards (PREVIOUS is renamed).
		bool noop[2] = {false, false}, rename[2] = {false, false};
		for (int ch = 0; ch < 2; ch++) {
			const ChanPlan& p = plan[ch];
			const TevSrc& x = p.op[0].s[0];
			const bool copy = !p.folded && p.nops == 1 && p.op[0].func == FN_REPLACE && p.op[0].scale == 0 && !x.k &&
			                  !x.mid && !x.inv && x.src == SRC_PREVIOUS && x.comp == (ch == CH_RGB ? 4 : 3) && prevOcc[ch] >= 0;
			rename[ch] = copy && prevOcc[ch] != dest[ch] && !(liveAfter[s] >> (2 * prevOcc[ch] + ch) & 1);
			noop[ch] = dead[ch] || (copy && prevOcc[ch] == dest[ch]) || rename[ch];
			if (noop[ch]) plan[ch].nops = 0;
		}
		const bool computes[2] = {!plan[CH_RGB].folded && !noop[CH_RGB], !plan[CH_A].folded && !noop[CH_A]};
		// The PICA stages this GX stage takes: the channels' operations end together, the
		// shorter one passing PREVIOUS through first.
		int nst = 0;
		for (int ch = 0; ch < 2; ch++)
			if (computes[ch] && plan[ch].nops > nst) nst = plan[ch].nops;
		if (nst == 0 && (computes[0] || computes[1])) nst = 1;
		const int first[2] = {nst - plan[CH_RGB].nops, nst - plan[CH_A].nops};  // stage of each channel's first op
		// An alpha-only stage (one operation on constants, the vertex colour or textures) goes
		// into the last PICA stage's alpha when that one passes alpha through and nothing needs
		// the alpha it passed.
		bool mergeA = false;
		if (nst == 1 && !computes[CH_RGB] && computes[CH_A] && plan[CH_A].nops == 1 && n >= 1 &&
		    !((st.buf_alpha >> (n - 1)) & 1)) {
			const PicaTevStage& q = st.stage[n - 1];
			const TevOp& o = plan[CH_A].op[0];
			bool srcOk = true, usesK = false, rgbK = false;
			for (int j = 0; j < o.n; j++) {
				const TevSrc& x = o.s[j];
				if (x.k) usesK = true;
				else if (x.mid || x.src == SRC_PREVIOUS || x.src == SRC_BUFFER) srcOk = false;
			}
			for (int j = 0; j < 3; j++) rgbK |= ((q.src_rgb >> (4 * j)) & 15) == SRC_CONSTANT;
			const int po = prevOcc[CH_A];
			const bool keepNone = po < 0 || po == dest[CH_A] || !((liveAfter[s] >> (2 * po + CH_A)) & 1);
			mergeA = srcOk && keepNone && !(usesK && rgbK) && q.src_alpha == SRC_PREVIOUS && q.op_alpha == 0 &&
			         q.func_alpha == FN_REPLACE && q.scale_alpha == 0;
		}
		const int stagesNeeded = mergeA ? 0 : nst;
		if (n + stagesNeeded > PICA_MAX_STAGES) {
			tevLogOnce("more than 6 combiner stages", s, N, ce, ae);
			return false;
		}

		// Values in PREVIOUS that this stage overwrites but later stages read go to the buffer:
		// the stage that produced them (n - 1) updates it, and it shows from stage n + 1 on.
		bool saved[2] = {false, false};
		const int prevBefore[2] = {prevOcc[0], prevOcc[1]};
		for (int ch = 0; ch < 2; ch++) {
			if (!computes[ch]) continue;
			const int r = prevOcc[ch];
			if (r < 0) continue;
			if (dest[ch] != r && (liveAfter[s] >> (2 * r + ch) & 1)) {
				const int b = bufOcc[ch];
				const bool bufFree = b < 0 || b == dest[ch] || !(liveAfter[s] >> (2 * b + ch) & 1);
				if (n < 1 || n - 1 > 3 || !bufFree || noSave[ch]) {
					tevLogOnce("no room to keep a register value", s, N, ce, ae);
					return false;
				}
				if (b >= 0) loc[b][ch].kind = LOC_LOST;
				if (ch == CH_RGB) st.buf_rgb |= uint8_t(1u << (n - 1));
				else st.buf_alpha |= uint8_t(1u << (n - 1));
				loc[r][ch].kind = LOC_BUF;
				bufOcc[ch] = r;
				saved[ch] = true;
				bufTouched[ch] = true;
			} else {
				loc[r][ch].kind = LOC_LOST;
			}
			prevOcc[ch] = -1;
		}
		// With several PICA stages, the later ones' inputs must still be what this GX stage read:
		// the buffer only of a channel not saved to now. PREVIOUS read there, of a channel an
		// earlier one overwrites, is read from the buffer instead: saved there by the stage
		// before (n - 1), it shows from stage n + 1 on.
		if (nst > 1) {
			bool bufRead[2] = {false, false};  // the buffer's present value, read by a later operation
			for (int ch = 0; ch < 2; ch++)
				for (int k = 0; k < plan[ch].nops; k++) {
					if (first[ch] + k < 1) continue;
					const TevOp& o = plan[ch].op[k];
					for (int j = 0; j < o.n; j++)
						if (!o.s[j].k && !o.s[j].mid && o.s[j].src == SRC_BUFFER) bufRead[srcChannel(o.s[j])] = true;
				}
			for (int ch = 0; ch < 2; ch++)
				for (int k = 0; k < plan[ch].nops; k++) {
					const int w = first[ch] + k;
					if (w < 1) continue;
					TevOp& o = plan[ch].op[k];
					for (int j = 0; j < o.n; j++) {
						TevSrc& x = o.s[j];
						if (x.k || x.mid) continue;
						const int xc = srcChannel(x);
						if (x.src == SRC_BUFFER && saved[xc]) {
							tevLogOnce("value overwritten between two combiner stages", s, N, ce, ae);
							return false;
						}
						if (x.src != SRC_PREVIOUS || !plan[xc].nops || first[xc] >= w) continue;
						const int r = prevBefore[xc];
						if (!saved[xc]) {
							const int b = bufOcc[xc];
							const bool bufFree = b < 0 || b == r || b == dest[xc] || !(liveAfter[s] >> (2 * b + xc) & 1);
							if (r < 0 || n < 1 || n - 1 > 3 || !bufFree || bufRead[xc] || noSave[xc]) {
								tevLogOnce("value overwritten between two combiner stages", s, N, ce, ae);
								return false;
							}
							if (b >= 0 && b != r) loc[b][xc].kind = LOC_LOST;
							if (xc == CH_RGB) st.buf_rgb |= uint8_t(1u << (n - 1));
							else st.buf_alpha |= uint8_t(1u << (n - 1));
							if (loc[r][xc].kind == LOC_PREV || loc[r][xc].kind == LOC_LOST) loc[r][xc].kind = LOC_BUF;
							bufOcc[xc] = r;
							saved[xc] = true;
							bufTouched[xc] = true;
						}
						x.src = SRC_BUFFER;
					}
				}
		}

		auto opRgb = [](const TevSrc& x) -> uint32_t {
			static const uint8_t k[5] = {0x4, 0x8, 0xC, 0x2, 0x0};
			return (x.k ? 0u : k[x.comp]) | (x.inv ? 1u : 0u);
		};
		auto opA = [](const TevSrc& x) -> uint32_t {
			static const uint8_t k[4] = {0x2, 0x4, 0x6, 0x0};
			return (x.k ? 0u : k[x.comp > 3 ? 3 : x.comp]) | (x.inv ? 1u : 0u);
		};
		// Emits the PICA stage(s).
		for (int w = 0; w < nst; w++) {
			PicaTevStage& ps = mergeA ? st.stage[n - 1] : st.stage[n++];
			const PicaTevStage kept = ps;
			if (!mergeA) memset(&ps, 0, sizeof ps);
			int16_t kv[4] = {0, 0, 0, 0};
			for (int ch = 0; ch < 2; ch++) {
				const ChanPlan& p = plan[ch];
				const TevOp* o = nullptr;
				if (computes[ch] && w >= first[ch]) o = &p.op[w - first[ch]];
				uint32_t srcs = SRC_PREVIOUS, ops = 0;
				uint8_t func = FN_REPLACE, scl = 0;
				if (o) {
					srcs = 0;
					for (int j = 0; j < 3; j++) {
						const TevSrc& x = j < o->n ? o->s[j] : o->s[0];
						uint32_t src = x.k ? SRC_CONSTANT : x.src;
						if (src >= SRC_PAIR) {  // a texture: its unit, given on first use
							const int pr = int(src - SRC_PAIR);
							if (unitOfPair[pr] < 0) {
								if (t.nUnits == PICA_MAX_TEX) {
									tevLogOnce("more than 3 textures sampled", s, N, ce, ae);
									return false;
								}
								unitOfPair[pr] = t.nUnits;
								t.unitPair[t.nUnits++] = pr;
							}
							src = SRC_TEX0 + uint32_t(unitOfPair[pr]);
						}
						srcs |= src << (4 * j);
						ops |= (ch == CH_RGB ? opRgb(x) : opA(x)) << (4 * j);
						if (x.k) {
							if (ch == CH_RGB) memcpy(kv, x.v, sizeof x.v);
							else kv[3] = x.v[0];
						}
					}
					func = o->func;
					scl = o->scale;
				}
				if (ch == CH_RGB) {
					ps.src_rgb = uint16_t(srcs);
					ps.op_rgb = uint16_t(ops);
					ps.func_rgb = func;
					ps.scale_rgb = scl;
				} else {
					ps.src_alpha = uint16_t(srcs);
					ps.op_alpha = uint16_t(ops);
					ps.func_alpha = func;
					ps.scale_alpha = scl;
				}
			}
			ps.color = uint32_t(clampByte(kv[0])) | uint32_t(clampByte(kv[1])) << 8 |
			           uint32_t(clampByte(kv[2])) << 16 | uint32_t(clampByte(kv[3])) << 24;
			if (mergeA) {  // the colour half stays as it was
				ps.src_rgb = kept.src_rgb;
				ps.op_rgb = kept.op_rgb;
				ps.func_rgb = kept.func_rgb;
				ps.scale_rgb = kept.scale_rgb;
				ps.color = (kept.color & 0x00FFFFFFu) | (ps.color & 0xFF000000u);
			}
		}
		// Where the stage's results live now.
		for (int ch = 0; ch < 2; ch++) {
			const int r = dest[ch];
			if (rename[ch]) {
				loc[prevOcc[ch]][ch].kind = LOC_LOST;
				if (bufOcc[ch] == r) bufOcc[ch] = -1;
				loc[r][ch].kind = LOC_PREV;
				prevOcc[ch] = r;
			}
			if (noop[ch]) continue;
			if (bufOcc[ch] == r) bufOcc[ch] = -1;
			if (computes[ch]) {
				loc[r][ch].kind = LOC_PREV;
				prevOcc[ch] = r;
			} else {
				if (prevOcc[ch] == r) prevOcc[ch] = -1;
				loc[r][ch] = TevLoc{LOC_CONST, {plan[ch].fv[0], plan[ch].fv[1], plan[ch].fv[2]}};
			}
		}
	}

	// The output: the last stage's colour and alpha registers, moved into PREVIOUS if needed.
	const int outReg[2] = {int((CE[N - 1] >> 22) & 3), int((AE[N - 1] >> 22) & 3)};
	// A constant output goes into the last stage when that stage passes its channel through.
	if (n > 0) {
		PicaTevStage& last = st.stage[n - 1];
		for (int ch = 0; ch < 2; ch++) {
			const TevLoc& l = loc[outReg[ch]][ch];
			if (prevOcc[ch] == outReg[ch] || l.kind != LOC_CONST) continue;
			uint16_t& src = ch == CH_RGB ? last.src_rgb : last.src_alpha;
			const uint16_t opv = ch == CH_RGB ? last.op_rgb : last.op_alpha;
			const uint8_t fn = ch == CH_RGB ? last.func_rgb : last.func_alpha, sc = ch == CH_RGB ? last.scale_rgb : last.scale_alpha;
			// A computed alpha there is not read after the last stage: the constant replaces it,
			// unless the stage's colour reads its constant's alpha.
			bool rgbReadsKA = false;
			for (int j = 0; j < 3; j++)
				rgbReadsKA |= ((last.src_rgb >> (4 * j)) & 15) == SRC_CONSTANT && ((last.op_rgb >> (4 * j)) & 14) == 2;
			const bool passes = src == SRC_PREVIOUS && opv == 0 && fn == FN_REPLACE && sc == 0;
			if (!passes && (ch != CH_A || rgbReadsKA)) continue;
			if (!passes) {
				last.op_alpha = 0;
				last.func_alpha = FN_REPLACE;
				last.scale_alpha = 0;
			}
			src = SRC_CONSTANT;
			if (ch == CH_RGB)
				last.color = (last.color & 0xFF000000u) | uint32_t(clampByte(l.v[0])) | uint32_t(clampByte(l.v[1])) << 8 |
				             uint32_t(clampByte(l.v[2])) << 16;
			else
				last.color = (last.color & 0x00FFFFFFu) | uint32_t(clampByte(l.v[0])) << 24;
			prevOcc[ch] = outReg[ch];
		}
	}
	if (n == 0 || prevOcc[CH_RGB] != outReg[CH_RGB] || prevOcc[CH_A] != outReg[CH_A]) {
		if (n == PICA_MAX_STAGES) {
			tevLogOnce("more than 6 combiner stages", N - 1, N, CE[N - 1], AE[N - 1]);
			return false;
		}
		PicaTevStage& ps = st.stage[n++];
		memset(&ps, 0, sizeof ps);
		int16_t kv[4] = {0, 0, 0, 0};
		for (int ch = 0; ch < 2; ch++) {
			const TevLoc& l = loc[outReg[ch]][ch];
			uint8_t src = SRC_PREVIOUS;
			if (l.kind == LOC_LOST) {
				tevLogOnce("output value lost", N - 1, N, CE[N - 1], AE[N - 1]);
				return false;
			}
			if (l.kind == LOC_BUF) src = SRC_BUFFER;
			if (l.kind == LOC_CONST) {
				src = SRC_CONSTANT;
				if (ch == CH_RGB) memcpy(kv, l.v, sizeof l.v);
				else kv[3] = l.v[0];
			}
			if (ch == CH_RGB) ps.src_rgb = src;
			else ps.src_alpha = src;
		}
		ps.color = uint32_t(clampByte(kv[0])) | uint32_t(clampByte(kv[1])) << 8 | uint32_t(clampByte(kv[2])) << 16 |
		           uint32_t(clampByte(kv[3])) << 24;
	}
	if (bufColorSet[CH_RGB])
		st.buf_color |= uint32_t(clampByte(bufColor[CH_RGB].v[0])) | uint32_t(clampByte(bufColor[CH_RGB].v[1])) << 8 |
		                uint32_t(clampByte(bufColor[CH_RGB].v[2])) << 16;
	if (bufColorSet[CH_A]) st.buf_color |= uint32_t(clampByte(bufColor[CH_A].v[0])) << 24;
	st.nstages = uint8_t(n);
	return true;
}

static void resetTev(PicaState& st, TevSetup& t) {
	memset(st.stage, 0, sizeof st.stage);
	st.buf_rgb = st.buf_alpha = 0;
	st.buf_color = 0;
	st.nstages = 0;
	t.nUnits = 0;
}

static int konstScalar(uint32_t kc);

// foldConstantStep's answer per TEV setup: whether the step folds and translates, the colour stages
// after it (the only part of the setup it changes) and the textures it leaves unread. Keyed by a
// hash of the setup as readTev and the texture lookups left it (pairMinA included), the white pairs,
// and the konst and TEV registers the trial translation reads. Two ways a set, the newer first: the
// Plaza has about 45 candidate draws a frame, and a 64-slot table lost about 10 of them every frame.
struct FoldMemo {
	uint64_t key;  // 0: empty
	bool fold;
	uint32_t colorEnv[16];
	bool unread[kMaxPairs];
};
static constexpr uint32_t kFoldMemoSets = 128;
static FoldMemo s_foldMemo[kFoldMemoSets][2];

// Whether foldConstantStep (below) can fold anything: a mask's compare step whose konst and the
// mask's lowest alpha make it the same everywhere (foldConstantStep's own first checks). Asked before
// its memo's key is hashed: while the goop is partly on (most frames in a goop stage) no step is
// constant, and the key (the whole TevSetup hashed, ~700 bytes, each translation) went unused:
// 37 of 465 a frame now get that far in Delfino Plaza.
static bool foldMayApply(const TevSetup& t) {
	for (uint32_t s0 = 0; s0 < t.numStages; s0++) {
		const uint32_t ce = t.colorEnv[s0];
		const int pm = t.stagePair[s0];
		if (((ce >> 16) & 3) != 3 || (ce >> 18) & 1 || pm < 0 || (ce & 0xFFFF) != 0x9ECF) continue;
		if (t.swap[(t.alphaEnv[s0] >> 2) & 3] != 0xE4) continue;
		const int k = konstScalar(t.ksel[s0] & 31);
		if (k >= 255 || (k >= 0 && t.pairMinA[pm] > k)) return true;
	}
	return false;
}

// A mask's step that is the same everywhere, folded: a stage compares a texture's alpha with a
// konst (REG = TA > K ? 1 : 0), which with K 255 is 0 everywhere and with K below the texture's
// lowest alpha 1. The stage becomes that constant, and pairs left unread are marked in unread:
// the mask itself, and a texture every stage weights by the side that is then 0 (lerp(tex, x, REG)
// with REG 1, lerp(x, tex, REG) with REG 0), its alpha, if read, replaced by the next stage's.
// Mario's goop and the Piantas' (Bianco Hills): four textures, two of them unread while the goop
// is all on or all off. False (t unchanged) when there is no such step.
static bool foldConstantStep(TevSetup& t, bool unread[kMaxPairs]) {
	for (uint32_t s0 = 0; s0 < t.numStages; s0++) {
		const uint32_t ce = t.colorEnv[s0];
		const int pm = t.stagePair[s0];
		if (((ce >> 16) & 3) != 3 || (ce >> 18) & 1 || pm < 0) continue;  // compare, greater than
		if ((ce & 0xFFFF) != 0x9ECF) continue;                             // texa > konst ? one : zero
		if (t.swap[(t.alphaEnv[s0] >> 2) & 3] != 0xE4) continue;          // texa: the texture's own alpha
		const int k = konstScalar(t.ksel[s0] & 31);
		if (k < 0) continue;
		const int v = k >= 255 ? 0 : t.pairMinA[pm] > k ? 1 : -1;
		if (v < 0) continue;
		const uint32_t reg = (ce >> 22) & 3, regIn = reg ? 2 * reg : 0;
		t.colorEnv[s0] = reg << 22 | 0x08FFF0 | (v ? 0xC : 0xF);  // REG = one or zero
		bool any = false;
		for (int p = 0; p < t.nPairs; p++) {
			bool seen = false, ok = true, regLive = false;
			for (uint32_t s = 0; s < t.numStages && ok; s++) {
				const uint32_t c = t.colorEnv[s], a = t.alphaEnv[s];
				if (t.stagePair[s] == p) {
					seen = true;
					const uint32_t ia = (c >> 12) & 15, ib = (c >> 8) & 15, ic = (c >> 4) & 15, id = c & 15;
					const bool texA = ia == 8 || ia == 9, texB = ib == 8 || ib == 9;
					if (id == 8 || id == 9 || ic == 8 || ic == 9 || ((c >> 16) & 3) == 3) ok = false;
					else if (texA || texB) ok = regLive && ic == regIn && !(texA && texB) && (texA ? v == 1 : v == 0);
					const uint32_t aa = (a >> 13) & 7, ab = (a >> 10) & 7, ac = (a >> 7) & 7, ad = (a >> 4) & 7;
					if (ok && (aa == 4 || ab == 4 || ac == 4 || ad == 4)) {  // its alpha: overwritten next
						const uint32_t dst = (a >> 22) & 3;
						if (s + 1 >= t.numStages) {
							ok = false;
						} else {
							const uint32_t c2 = t.colorEnv[s + 1], a2 = t.alphaEnv[s + 1];
							bool readsDst = ((a2 >> 22) & 3) != dst;
							for (int i = 0; i < 4; i++) {
								readsDst |= ((a2 >> (4 + 3 * i)) & 7) == dst;
								readsDst |= ((c2 >> (4 * i)) & 15) == 2 * dst + 1;
							}
							if (readsDst) ok = false;
						}
					}
				}
				if (((c >> 22) & 3) == reg) regLive = s == s0;  // the step's register, from s0 until written over
			}
			unread[p] = seen && ok;
			any |= unread[p];
		}
		if (any) return true;
		t.colorEnv[s0] = ce;
	}
	return false;
}

// translateTev, and when the setup cannot be expressed, approximations of it, in order: scale
// 1/2 drawn at 1; past three textures, one of them read as white; the first k stages in full
// and the rest passing the colour through (keeping their alpha, then not), for the largest k.
static bool translateTevFallback(TevSetup& tev, const bool pwhite[kMaxPairs], PicaState& st) {
	if (translateTev(tev, pwhite, st)) return true;
	const TevSetup full = tev;
	bool ok = false;
	s_tevHalfExact = false;
	resetTev(st, tev);
	if (translateTev(tev, pwhite, st)) {
		tevLogOnce("scale 1/2 drawn at 1 (stages)", 0, full.numStages, full.colorEnv[0], full.alphaEnv[0]);
		ok = true;
	}
	bool white[kMaxPairs];
	memcpy(white, pwhite, sizeof white);
	int nTex = 0;
	for (int p = 0; p < full.nPairs; p++) nTex += !pwhite[p];
	// Past three textures, one read as its average colour (pairConst): small ones first (lighting
	// ramps, up to 32x32), then trailing stages dropped, then any texture (an EFB copy last).
	int order[kMaxPairs], nOrder = 0;
	for (int p = 0; p < full.nPairs; p++)
		if (!pwhite[p]) order[nOrder++] = p;
	std::sort(order, order + nOrder, [&](int a, int b) {
		const uint32_t sa = full.pairTexels[a] ? full.pairTexels[a] : ~0u, sb = full.pairTexels[b] ? full.pairTexels[b] : ~0u;
		return sa != sb ? sa < sb : a > b;
	});
	// Selectors: pairs a compare reads, or a lerp's factor between two inputs. Averaged, they
	// would pick one side everywhere (often the dark one); they read as white instead.
	bool selector[kMaxPairs] = {};
	for (uint32_t s = 0; s < full.numStages; s++) {
		const int pr = full.stagePair[s];
		if (pr < 0) continue;
		const uint32_t ce = full.colorEnv[s], ae = full.alphaEnv[s];
		const uint32_t ca = (ce >> 12) & 15, cb = (ce >> 8) & 15, cc = (ce >> 4) & 15;
		const uint32_t aa = (ae >> 13) & 7, ab = (ae >> 10) & 7, ac = (ae >> 7) & 7;
		if (((ce >> 16) & 3) == 3 && (ca == 8 || ca == 9 || cb == 8 || cb == 9)) selector[pr] = true;
		if (((ae >> 16) & 3) == 3 && (aa == 4 || ab == 4)) selector[pr] = true;
		if ((cc == 8 || cc == 9) && ca != 15 && cb != 15 && ca != cb) selector[pr] = true;
		if (ac == 4 && aa != 7 && ab != 7 && aa != ab) selector[pr] = true;
	}
	// small: intensity textures (ramps, detail) up to 32x32, not selectors; else any texture.
	auto averaged = [&](bool small) {
		for (int i = 0; i < nOrder && !ok && nTex > PICA_MAX_TEX; i++) {
			const int p = order[i];
			const bool intensity = full.pairFmt[p] <= 3;
			if (small && !(intensity && !selector[p] && full.pairTexels[p] && full.pairTexels[p] <= 1024)) continue;
			white[p] = true;
			tev = full;
			if (selector[p])
				for (int c = 0; c < 4; c++) tev.pairConst[p][c] = 255;
			resetTev(st, tev);
			if ((ok = translateTev(tev, white, st)))
				tevLogOnce(selector[p] ? "drawn with a texture read as white" : "drawn with a texture read as its average",
				           uint32_t(p), full.numStages, full.colorEnv[0], full.alphaEnv[0]);
			else
				white[p] = false;
		}
	};
	averaged(true);
	// The first k stages in full, the rest passing a register through. Which register: one
	// holding colour from a colour texture (not an intensity ramp or mask) as the first k stages
	// leave it, the material's output register first, then the latest written; else the output
	// register, else the one the k-th stage writes.
	const uint32_t outC = (full.colorEnv[full.numStages - 1] >> 22) & 3, outA = (full.alphaEnv[full.numStages - 1] >> 22) & 3;
	for (int k = int(full.numStages) - 1; k >= 1 && !ok; k--) {
		bool coloured[4] = {false, false, false, false};
		int lastWrite[4] = {-1, -1, -1, -1};
		for (int s = 0; s < k; s++) {
			const uint32_t ce = full.colorEnv[s];
			const int pr = full.stagePair[s];
			bool c = false;
			for (int in = 0; in < 4; in++) {
				const uint32_t v = (ce >> (4 * in)) & 15;
				if (v < 8) c |= coloured[v >> 1];
				else if (v == 8 && pr >= 0 && !white[pr] && full.pairFmt[pr] > 3) c = true;
			}
			const int d = int((ce >> 22) & 3);
			coloured[d] = c;
			lastWrite[d] = s;
		}
		uint32_t cand[6];
		int nc = 0;
		if (coloured[outC]) cand[nc++] = outC;
		for (int n = 0; n < 4; n++) {  // the other coloured registers, latest written first
			int best = -1;
			for (int r = 0; r < 4; r++) {
				bool used = false;
				for (int q = 0; q < nc; q++) used |= cand[q] == uint32_t(r);
				if (!used && coloured[r] && (best < 0 || lastWrite[r] > lastWrite[best])) best = r;
			}
			if (best >= 0) cand[nc++] = uint32_t(best);
		}
		if (!nc) {
			cand[nc++] = outC;
			const uint32_t lc = (full.colorEnv[k - 1] >> 22) & 3;
			if (lc != outC) cand[nc++] = lc;
		}
		for (int ci = 0; ci < nc && !ok; ci++) {
			for (int keepAlpha = 1; keepAlpha >= 0 && !ok; keepAlpha--) {
				tev = full;
				const uint32_t keepC = cand[ci], keepA = keepAlpha ? outA : (full.alphaEnv[k - 1] >> 22) & 3;
				for (uint32_t s = uint32_t(k); s < full.numStages; s++) {
					tev.colorEnv[s] = 0x08FFF0 | 2 * keepC;
					if (!keepAlpha) tev.alphaEnv[s] = 0x08FF80 | keepA << 4;
				}
				resetTev(st, tev);
				if ((ok = translateTev(tev, white, st)))
					tevLogOnce(keepAlpha ? "drawn with the colour of its first stages" : "drawn with its first stages only",
					           uint32_t(k), full.numStages, full.colorEnv[0], full.alphaEnv[0]);
			}
		}
	}
	averaged(false);
	s_tevHalfExact = true;
	if (ok) {
		memcpy(tev.colorEnv, full.colorEnv, sizeof tev.colorEnv);  // as the game set them, for the dump
		memcpy(tev.alphaEnv, full.alphaEnv, sizeof tev.alphaEnv);
	}
	return ok;
}

// The setup checked against GX's arithmetic (gx3ds_tevsym.cpp, tevSymError) and, when the
// translation is off by more than kTevSymAccept, compiled through its algebra (tevSymCompile);
// the more accurate one is drawn. The decision is kept per setup with its constants left out
// (tevStructKey) but for which registers are past 0-255: later setups that differ only there
// (colours animated every frame) reuse the translation without a check, or compile with the
// variant chosen, without the search.
static const int kTevSymAccept = 24, kTevSymMargin = 8;  // thousandths (as tevSymError)
static SlabMap<uint64_t, int8_t> s_tevSymChoice;  // structure -> variant (-1: the translation)

static uint64_t tevStructKey(const TevSetup& t, const bool pwhite[kMaxPairs]) {
	uint64_t h = 1469598103934665603ull;
	auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
	mix(t.numStages);
	for (uint32_t s = 0; s < t.numStages; s++) {
		mix(t.colorEnv[s]);
		mix(t.alphaEnv[s]);
		mix(t.order[s]);
		mix(t.ksel[s]);
	}
	for (int i = 0; i < 4; i++) mix(t.swap[i]);
	uint32_t flags = 0;
	for (int p = 0; p < t.nPairs; p++) flags |= uint32_t(pwhite[p]) << p;
	for (int c = 0; c < 2; c++)
		flags |= uint32_t(t.rgbVarying[c] | t.aVarying[c] << 1 | t.chanSpec[c] << 2) << (8 + 4 * c);
	// Which TEV registers hold a component outside 0-255 (GX's signed 11 bits): the translation clamps
	// its operations at 0 and 1 where GX does not, so it can be exact for a structure's in-range
	// colours and off for over-range ones (#193: a Pianta's skin, C0 = 350 360 340, took the choice
	// other Piantas' in-range colours made on an earlier stage, and came out neon).
	uint32_t over = 0;
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++) {
			const int v = tevRegComp(r, c);
			over |= uint32_t(v < 0 || v > 255) << r;
		}
	mix(flags | uint32_t(t.nPairs) << 16 | uint32_t(t.rasRgbChan) << 20 | uint32_t(t.rasAChan) << 22 | over << 24);
	return h;
}

static void tevSymImprove(TevSetup& tev, const bool pwhite[kMaxPairs], PicaState& st, bool& translated) {
	tev.symErrOld = tev.symErrNew = -1;
	tev.symUsed = false;
	if (tev.numStages < 2 || tev.nPairs > kTevSymPairs) return;
	TevSymIn in;
	memset(&in, 0, sizeof in);
	in.numStages = int(tev.numStages);
	for (uint32_t s = 0; s < tev.numStages; s++) {
		in.ce[s] = tev.colorEnv[s];
		in.ae[s] = tev.alphaEnv[s];
		in.order[s] = tev.order[s];
		in.ksel[s] = tev.ksel[s];
		in.stagePair[s] = tev.stagePair[s];
	}
	for (int i = 0; i < 4; i++) in.swap[i] = uint8_t(tev.swap[i]);
	for (int r = 0; r < 4; r++) {
		const uint32_t ra = rs.bp[BP_TEV_REG + 2 * r], bg = rs.bp[BP_TEV_REG + 2 * r + 1];
		in.reg[r][0] = int16_t(sext11(ra & 0x7FF));
		in.reg[r][1] = int16_t(sext11((bg >> 12) & 0x7FF));
		in.reg[r][2] = int16_t(sext11(bg & 0x7FF));
		in.reg[r][3] = int16_t(sext11((ra >> 12) & 0x7FF));
		const uint32_t ka = rs.kreg[2 * r], kb = rs.kreg[2 * r + 1];
		in.konst[r][0] = uint8_t(ka & 0xFF);
		in.konst[r][1] = uint8_t((kb >> 12) & 0xFF);
		in.konst[r][2] = uint8_t(kb & 0xFF);
		in.konst[r][3] = uint8_t((ka >> 12) & 0xFF);
	}
	in.nPairs = tev.nPairs;
	for (int p = 0; p < tev.nPairs; p++) {
		in.pairConst[p] = pwhite[p];
		for (int c = 0; c < 4; c++) in.pairValue[p][c] = tev.pairConst[p][c];
	}
	in.rasRgbChan = tev.rasRgbChan;
	in.rasAChan = tev.rasAChan;
	for (int c = 0; c < 2; c++) {
		in.rgbVarying[c] = tev.rgbVarying[c];
		in.aVarying[c] = tev.aVarying[c];
		in.chanSpec[c] = tev.chanSpec[c];
		for (int k = 0; k < 4; k++) in.rasConst[c][k] = tev.rasConst[c][k];
	}
	TevSymOut out;
	auto adopt = [&] {
		memcpy(st.stage, out.stage, sizeof st.stage);
		st.nstages = uint8_t(out.nstages);
		st.buf_rgb = out.buf_rgb;
		st.buf_alpha = out.buf_alpha;
		st.buf_color = out.buf_color;
		tev.nUnits = out.nUnits;
		for (int u = 0; u < PICA_MAX_TEX; u++) tev.unitPair[u] = u < out.nUnits ? out.unitPair[u] : 0;
		translated = true;
		tev.symUsed = true;
		s_tevSymUsed++;
	};
	// A setup holding a register past 0-255 is never drawn translated on another draw's word: the
	// translation clamps where GX does not, and a check can pass for one draw's colours and fail for
	// the next ones' (#238: a Boo almost faded out passed with the clamp, and every Boo of its
	// structure, the pink ones' 600 270 220 included, was then drawn clamped, washed out).
	bool over = false;
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++) over |= in.reg[r][c] < 0 || in.reg[r][c] > 255;
	const uint64_t key = tevStructKey(tev, pwhite);
	auto it = s_tevSymChoice.find(key);
	const int known = it != s_tevSymChoice.end() ? it->second : -2;  // -2: none yet
	if (known == -1 && !over) return;
	if (known >= 0 && tevSymCompileChoice(in, known, out)) {
		adopt();
		return;
	}
	// A translation found good enough for a setup the structure's choice does not settle (registers
	// past 0-255, or a variant that does not fit these colours) is kept for these exact registers.
	uint64_t keyExact = key;
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++)
			keyExact = (keyExact ^ (uint64_t(uint16_t(in.reg[r][c])) << 8 | in.konst[r][c])) * 1099511628211ull;
	if ((over || known >= 0) && s_tevSymChoice.find(keyExact) != s_tevSymChoice.end()) return;
	TevSymOut old;
	memset(&old, 0, sizeof old);
	memcpy(old.stage, st.stage, sizeof old.stage);
	old.nstages = st.nstages;
	old.buf_rgb = st.buf_rgb;
	old.buf_alpha = st.buf_alpha;
	old.buf_color = st.buf_color;
	old.nUnits = tev.nUnits;
	for (int u = 0; u < PICA_MAX_TEX; u++) old.unitPair[u] = tev.unitPair[u];
	const int eOld = translated ? tevSymError(in, old) : 1 << 14;
	s_tevSymChecks++;
	tev.symErrOld = int16_t(eOld);
	int choice = -1;
	if (eOld > kTevSymAccept) {
		int eNew;
		s_tevSymCompiles++;
		if (tevSymCompile(in, out, &eNew, &choice) && eNew + kTevSymMargin < eOld) {
			tev.symErrNew = int16_t(eNew);
			adopt();
		} else {
			choice = -1;
		}
	}
	// Kept for the structure: a compile's variant, or the translation for an in-range setup with no
	// variant chosen yet; any other translation for these exact registers only.
	if (s_tevSymChoice.size() >= 4096) s_tevSymChoice.clear();
	s_tevSymChoice[choice < 0 && (over || known >= 0) ? keyExact : key] = int8_t(choice);
}


static int konstScalar(uint32_t kc) {  // a konst selector's value when it is one value for r, g, b (else -1)
	static const int k8[8] = {255, 223, 191, 159, 127, 95, 63, 31};
	if (kc < 8) return k8[kc];
	if (kc < 16) return -1;
	const uint32_t i = kc & 3, comp = (kc - 16) >> 2;  // r, g, b, a
	const uint32_t ra = rs.kreg[2 * i], bg = rs.kreg[2 * i + 1];
	return int(comp == 0 ? ra & 0xFF : comp == 1 ? (bg >> 12) & 0xFF : comp == 2 ? bg & 0xFF : (ra >> 12) & 0xFF);
}


// The TEV colour registers (PREV, C0-C2) and konst colours (K0-K3) as the key holds them: only those
// the stages in use can read. The translation loads all of them as constants, but a value reaches
// the combiner only through a stage input that selects it (C0-C2, PREV), a konst selection a stage's
// KONST input reads (K0-K3),
// or as the output register (PREV, also each stage's destination, whose untouched half carries
// through). A register nothing selects holds whatever an earlier draw left there (J3D's single-stage
// TEV block writes no colours), so keying it would key a material by draw history; it is zeroed.
// The key's texture word: which pairs read as white (no texture), which read a colour format (the
// truncating fallback picks the register to pass through by it: pairFmt > 3), and the pair count.
static inline uint32_t tevKeyPairs(const TevSetup& t, const bool pwhite[kMaxPairs], int nPairs) {
	uint32_t white = 0, colour = 0;
	for (int p = 0; p < nPairs; p++) {
		white |= uint32_t(pwhite[p]) << p;
		colour |= uint32_t(!pwhite[p] && t.pairFmt[p] > 3) << p;
	}
	return white | colour << 8 | uint32_t(nPairs) << 16;
}

// The swap tables (each split over two ksel registers' low bits) the stages in use select (alpha env
// rswap, tswap), and table 0, which a special case reads directly; the others hold what the material's
// block variant or an earlier draw left (J3DTevBlock1 writes none). Bit i: table i.
static inline uint32_t tevSwapUsed(const uint32_t* alphaEnv, uint32_t nStages, uint32_t stride) {
	uint32_t m = 1u;
	for (uint32_t s = 0; s < nStages; s++) {
		const uint32_t ae = alphaEnv[s * stride];
		m |= 1u << (ae & 3) | 1u << ((ae >> 2) & 3);
	}
	return m;
}

// Whether stage s's colour / alpha half reads its konst selection (an input KONST: colour 14, alpha 6).
static inline bool tevStageKonstC(uint32_t ce) {
	for (int i = 0; i < 4; i++)
		if (((ce >> (4 * i)) & 15) == 14) return true;
	return false;
}
static inline bool tevStageKonstA(uint32_t ae) {
	for (int i = 0; i < 4; i++)
		if (((ae >> (4 + 3 * i)) & 7) == 6) return true;
	return false;
}

static void tevKeyRegs(uint32_t treg[8], uint32_t kreg[8]) {
	const uint32_t nStages = ((rs.bp[BP_GENMODE] >> 10) & 15) + 1;
	uint32_t regs = 1u, ks = 0;  // bit r: TEV register r (0 PREV, 1-3 C0-C2); bit i: konst Ki
	for (uint32_t s = 0; s < nStages; s++) {
		const uint32_t ce = rs.bp[BP_TEV_COLOR_ENV + 2 * s], ae = rs.bp[BP_TEV_COLOR_ENV + 2 * s + 1];
		for (int i = 0; i < 4; i++) {
			const uint32_t c = (ce >> (4 * i)) & 15, a = (ae >> (4 + 3 * i)) & 7;
			if (c < 8) regs |= 1u << (c >> 1);  // CPREV/APREV, C0/A0, C1/A1, C2/A2
			if (a < 4) regs |= 1u << a;         // APREV, A0-A2
		}
		regs |= 1u << ((ce >> 22) & 3);
		regs |= 1u << ((ae >> 22) & 3);
		const uint32_t ksw = rs.bp[BP_TEV_KSEL + (s >> 1)];
		const uint32_t sel = (s & 1) ? (ksw >> 14) & 0x3FF : (ksw >> 4) & 0x3FF;
		const uint32_t kc = sel & 31, ka = (sel >> 5) & 31;
		if (kc >= 12 && tevStageKonstC(ce)) ks |= 1u << (kc < 16 ? kc - 12 : kc & 3);
		if (ka >= 16 && tevStageKonstA(ae)) ks |= 1u << (ka & 3);
	}
	for (int r = 0; r < 4; r++) {
		const bool on = (regs >> r) & 1, kon = (ks >> r) & 1;
		treg[2 * r] = on ? rs.bp[BP_TEV_REG + 2 * r] : 0;
		treg[2 * r + 1] = on ? rs.bp[BP_TEV_REG + 2 * r + 1] : 0;
		kreg[2 * r] = kon ? rs.kreg[2 * r] : 0;
		kreg[2 * r + 1] = kon ? rs.kreg[2 * r + 1] : 0;
	}
}

// The key's inputs as one line of text, field by field (name=value, hex), in tevCacheKey's order and
// with its trimming (modelprep --keytext): to match a game's draws against the bakes of a material,
// by adding a print of it where the game misses, and name the differing input.
[[maybe_unused]] static int tevKeyText(char* out, size_t n, const TevSetup& t, const bool pwhite[kMaxPairs], int nPairs) {
	const uint32_t nStages = ((rs.bp[BP_GENMODE] >> 10) & 15) + 1, nHalf = (nStages + 1) / 2;
	int at = snprintf(out, n, "gen=%lx env=", (unsigned long)rs.bp[BP_GENMODE]);
	auto put = [&](const char* f, unsigned long v) {
		if (at >= 0 && size_t(at) < n) at += snprintf(out + at, n - at, f, v);
	};
	for (uint32_t i = 0; i < 2 * nStages; i++) put(i ? ",%lx" : "%lx", rs.bp[BP_TEV_COLOR_ENV + i]);
	if (nStages == 1 && (tevStageKonstC(rs.bp[BP_TEV_COLOR_ENV]) || tevStageKonstA(rs.bp[BP_TEV_COLOR_ENV + 1])))
		put(" ksel=%lx", rs.bp[BP_TEV_KSEL] & 0x3FF0u);
	for (uint32_t i = 0; i < nHalf && nStages > 1; i++)
		put(i ? ",%lx" : " ksel=%lx", ((nStages & 1) && i == nHalf - 1 ? rs.bp[BP_TEV_KSEL + i] & 0x3FFFu : rs.bp[BP_TEV_KSEL + i]) & ~0xFu);
	{
		const uint32_t used = tevSwapUsed(&rs.bp[BP_TEV_COLOR_ENV + 1], nStages, 2);
		for (int i = 0; i < 4; i++)
			put(i ? ",%lx" : " swap=%lx", (used >> i) & 1 ? (rs.bp[BP_TEV_KSEL + 2 * i] & 15) | (rs.bp[BP_TEV_KSEL + 2 * i + 1] & 15) << 4 : 0);
	}
	for (uint32_t i = 0; i < nHalf; i++)
		put(i ? ",%lx" : " tref=%lx", (nStages & 1) && i == nHalf - 1 ? rs.bp[BP_TREF + i] & 0xFFFu : rs.bp[BP_TREF + i]);
	uint32_t treg[8], kreg[8];
	tevKeyRegs(treg, kreg);
	for (int i = 0; i < 8; i++) put(i ? ",%lx" : " treg=%lx", treg[i]);
	for (int i = 0; i < 8; i++) put(i ? ",%lx" : " kreg=%lx", kreg[i]);
	const uint32_t pairs = tevKeyPairs(t, pwhite, nPairs);
	const float rows = efbRowScale();
	uint32_t rowBits;
	memcpy(&rowBits, &rows, 4);
	put(" cmode0=%lx", rs.bp[BP_CMODE0] & 0x1FE3u);
	put(" acmp=%lx", rs.bp[BP_ALPHACOMPARE] & 0xFFFFFF);
	put(" rows=%lx", rowBits);
	put(" chan=%lx", rs.xfReg[XFR_COLOR0CTRL]);
	put(",%lx", rs.xfReg[XFR_COLOR0CTRL + 1]);
	put(",%lx", rs.xfReg[XFR_ALPHA0CTRL]);
	put(",%lx", rs.xfReg[XFR_ALPHA0CTRL + 1]);
	put(" mat=%lx", rs.xfReg[XFR_MAT0]);
	put(",%lx", rs.xfReg[XFR_MAT0 + 1]);
	put(" fmt=%lx", r_fmt);
	put(" pairs=%lx", pairs);
	return at;
}

static uint64_t tevCacheKey(const TevSetup& t, const bool pwhite[kMaxPairs], int nPairs, bool debug,
                            PicaTex* const ptex[kMaxPairs]) {
	// The TEV registers (BP 0xC0-0xE7: colour and alpha stages, then the TEV registers), konst
	// selections, orders and konst colours, hashed as blocks with the 32-bit hash; then the few
	// registers the draw's PICA state is worked out from (currentPicaState, alphaTest), raw, so a hit
	// takes the entry's state without working it out. (The key once hashed that state bytewise with a
	// 64-bit FNV step per word, about 115 dependent 64-bit multiplies: ~1 ms a frame on a console.)
	// Only the stages in use are hashed: a material writes the stage-env (0xC0+2s) and order (0x28)
	// registers for its numStages stages, leaving the higher ones at whatever the previous draw left;
	// the renderer reads only numStages, so hashing the stale tail would key the same material
	// differently by draw history (and defeats an offline bake, whose keys must be reproducible).
	const uint32_t nStages = ((rs.bp[BP_GENMODE] >> 10) & 15) + 1;
	uint64_t h = hashBytes(&rs.bp[BP_TEV_COLOR_ENV], 2 * nStages * sizeof rs.bp[0]);
	uint32_t treg[8], kreg[8];
	tevKeyRegs(treg, kreg);  // the TEV colour registers and konst colours the stages can read
	h = hashBytes(treg, sizeof treg, h);
	// Each ksel/order register packs two stages (an even one in the low half, the odd one in the high
	// half). The ksel registers (konst selections + swap tables) are written by every TEV-block variant
	// except the single-stage one (J3DTevBlock1), which writes none and leaves them at the previous
	// draw's values; the registers beyond the stages in use are also unreliable (the block variant is
	// sized by max(stageNum, texGenNum), so the high registers hold per-stage or repeated sels or stale
	// values depending on the variant). The renderer reads ksel/order only for the stages in use, so
	// hash just those registers (ceil(nStages/2), none of ksel for a single stage) AND, when nStages is
	// odd, drop the unused odd stage's half of the last register -- it is stale and would key the
	// material by draw history. tevKeyTrim copies the used registers with that half masked off.
	const uint32_t nHalf = (nStages + 1) / 2;
	uint32_t swapBits = 0xFu;  // the ksel registers' swap-table bits, keyed apart below
	auto tevKeyTrim = [&](uint32_t base, uint32_t usedHalfMask) {
		uint32_t w[8];
		for (uint32_t i = 0; i < nHalf; i++) w[i] = rs.bp[base + i] & ~swapBits;
		if (nStages & 1) w[nHalf - 1] &= usedHalfMask;  // keep only the even (used) stage's half
		return hashBytes(w, nHalf * sizeof w[0], h);
	};
	if (nStages > 1) h = tevKeyTrim(BP_TEV_KSEL, 0x3FFFu);  // the used stages' konst sels (4-13, 14-23)
	else if (tevStageKonstC(rs.bp[BP_TEV_COLOR_ENV]) || tevStageKonstA(rs.bp[BP_TEV_COLOR_ENV + 1])) {
		// A single stage that reads konst: its selection is read, though the register is the previous
		// draw's when the material's block wrote none (J3DTevBlock1), so it is keyed (swap bits out).
		const uint32_t k0 = rs.bp[BP_TEV_KSEL] & 0x3FF0u;
		h = hashBytes(&k0, sizeof k0, h);
	}
	swapBits = 0;
	h = tevKeyTrim(BP_TREF, 0xFFFu);                        // the used stage's 12-bit order half
	{
		uint32_t sw[4] = {0, 0, 0, 0};
		const uint32_t used = tevSwapUsed(&rs.bp[BP_TEV_COLOR_ENV + 1], nStages, 2);
		for (int i = 0; i < 4; i++)
			if ((used >> i) & 1) sw[i] = (rs.bp[BP_TEV_KSEL + 2 * i] & 15) | (rs.bp[BP_TEV_KSEL + 2 * i + 1] & 15) << 4;
		h = hashBytes(sw, sizeof sw, h);
	}
	h = hashBytes(kreg, sizeof kreg, h);
	const uint32_t pairs = tevKeyPairs(t, pwhite, nPairs), white = pairs & 0xFFu;
	const float rows = efbRowScale();
	uint32_t rowBits;
	memcpy(&rowBits, &rows, 4);
	// Only the registers that choose the combiner program are keyed. The PICA pipeline state the entry
	// used to carry (ZMODE depth, CMODE1 dst-alpha, PE_CONTROL z-compare-location, the 3DS stencil) is
	// now rebuilt per-draw from rs.bp when the cache is read (currentPicaState), so it must NOT be keyed
	// -- the combiner translation never reads it. CMODE0 is kept masked to the bits GDSetBlendMode
	// actually writes (0x1FE3: blend enable/factors/logic/subtract): isGroundGlintSetup selects its
	// combiner by the blend equation/factors, so those must stay, but CMODE0's colour/alpha-update and
	// dither bits (2,3,4) are left over from the previous draw (the blend write masks them off), which
	// keyed the same material by draw history and broke an offline bake -- masking them out makes the
	// key reproducible. PE_CONTROL (the EFB format) and the scissor are not keyed either: no combiner
	// translation reads them (they feed the per-draw pipeline state, and the scissor efbRowScale,
	// whose result is keyed as rowBits).
	const uint32_t m[] = {rs.bp[BP_GENMODE], rs.bp[BP_CMODE0] & 0x1FE3u, rs.bp[BP_ALPHACOMPARE] & 0xFFFFFF, rowBits,
	                      rs.xfReg[XFR_COLOR0CTRL], rs.xfReg[XFR_COLOR0CTRL + 1], rs.xfReg[XFR_ALPHA0CTRL],
	                      rs.xfReg[XFR_ALPHA0CTRL + 1], rs.xfReg[XFR_MAT0], rs.xfReg[XFR_MAT0 + 1], r_fmt,
	                      pairs | uint32_t(debug) << 24};
	h = hashBytes(m, sizeof m, h);
	if (nPairs - __builtin_popcount(white) > PICA_MAX_TEX)  // one may be read as its average: per texture
		h = hashBytes(ptex, size_t(nPairs) * sizeof ptex[0], h);
	return h;
}

// models.pak (modelpak.h) stores TevSetup and the combiner stages as raw bytes: this signature of
// their layout is written by the tool and checked by the game, so a pack from a build whose structs
// differ is refused instead of misread. Here, in the core both include, so both compute it alike.
static uint32_t tevPackLayout() {
	const uint32_t f[] = {uint32_t(sizeof(TevSetup)),           uint32_t(offsetof(TevSetup, nPairs)),
	                      uint32_t(offsetof(TevSetup, rasConst)), uint32_t(offsetof(TevSetup, pairConst)),
	                      uint32_t(offsetof(TevSetup, nUnits)),   uint32_t(offsetof(TevSetup, unitPair)),
	                      uint32_t(offsetof(TevSetup, symErrOld)), uint32_t(offsetof(TevSetup, movieGate)),
	                      uint32_t(sizeof(PicaTevStage)),        uint32_t(PICA_MAX_STAGES),
	                      uint32_t(kMaxPairs),                   uint32_t(PICA_MAX_TEX)};
	return uint32_t(hashBytes(f, sizeof f, 0x4D444C50u));
}
