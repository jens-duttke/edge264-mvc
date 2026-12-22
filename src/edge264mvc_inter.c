#include "edge264mvc_internal.h"

#define pack_w(w0, w1) ((int)((unsigned)(w1) << 8 | (w0) & 255)) // w1 may be negative
static int release_terminal_task_dependencies(Edge264MvcDecoder *dec);
static noinline void known_mb_bound(Edge264MvcContext *ctx, int32_t mb_bound, int claimed);

/**
 * Wait until the frame in slot pic has made all macroblocks below addr final
 * (decoded and deblocked), i.e. until its deblock frontier reaches addr. This
 * is what lets a task start while its references are still being decoded:
 * every read of another frame's samples or macroblock data is preceded by a
 * call to await_frame_progress. Single-threaded decoding never waits, since
 * the references of a task are always complete (or concealed) when it runs.
 */
static noinline void wait_frame_progress(Edge264MvcContext *ctx, int pic, int32_t addr) {
	Edge264MvcDecoder *dec = ctx->d;
	if (ctx->thread_id < 0)
		return;
	for (int i = 0; i < 256; i++) {
		#if defined(__x86_64__) || defined(__i386__)
			__builtin_ia32_pause();
		#endif
		if (__atomic_load_n(&dec->next_deblock_addr[pic], __ATOMIC_ACQUIRE) >= addr)
			return;
	}
	// When it comes to sleeping, ask to be woken two rows beyond what we need,
	// so that a task decoding faster than its reference does not sleep and
	// wake at every row of it. In pictures below 1080p, whose few rows bound how
	// many of them decode at once, waiting longer than needed costs more than that.
	int32_t wake_addr = addr + (ctx->t.pic_height_in_mbs < 60 ? 0 : 2) * ctx->t.pic_width_in_mbs;
	pthread_mutex_lock(&dec->lock);
	while (__atomic_load_n(&dec->next_deblock_addr[pic], __ATOMIC_ACQUIRE) < addr) {
		// A slice started before its bound was known learns it here too, as the
		// parser waits for that before starting a later picture (settle_mb_bounds),
		// and wakes it through task_wait_pic.
		int32_t mb_bound;
		if (ctx->t.mb_bound == BOUND_UNKNOWN &&
			(mb_bound = __atomic_load_n(&dec->task_bounds[ctx->task_id], __ATOMIC_ACQUIRE)) != BOUND_UNKNOWN) {
			pthread_mutex_unlock(&dec->lock);
			known_mb_bound(ctx, mb_bound, 1);
			pthread_mutex_lock(&dec->lock);
			continue;
		}
		// conceals pic (or a frame its pending writer depends on) if a damaged
		// slice left it incomplete with no task left to finish it
		if (!release_terminal_task_dependencies(dec)) {
			dec->task_wait_pic[ctx->task_id] = pic;
			wait_frame_locked(dec, pic, wake_addr);
			dec->task_wait_pic[ctx->task_id] = -1;
		}
	}
	pthread_mutex_unlock(&dec->lock);
}
static always_inline void await_frame_progress(Edge264MvcContext *ctx, int pic, int32_t addr) {
	if (__builtin_expect(__atomic_load_n(&ctx->d->next_deblock_addr[pic], __ATOMIC_ACQUIRE) < addr, 0))
		wait_frame_progress(ctx, pic, addr);
}

/**
 * Wait until the macroblock rows up to mby of the current picture are final in
 * the reference picture ref. In interlaced streams the field and frame
 * pictures of a frame differ in rows: a field row spans two frame rows, and
 * a frame read of a frame held as fields needs both of them (see FIELD_ID).
 */
static always_inline void await_reference(Edge264MvcContext *ctx, int ref, int mby) {
	int width = ctx->t.pic_width_in_mbs;
	if (!ctx->t.interlaced) {
		await_frame_progress(ctx, ref, (mby + 1) * width);
		return;
	}
	int slot = ref & (FIELD_ID - 1);
	if (ctx->t.field_frames >> slot & 1) {
		if (ctx->t.field_pic_flag) {
			await_frame_progress(ctx, ref, (mby + 1) * width);
		} else {
			// a row final below the frontier of a field is so up to 4 rows before the
			// end of its macroblock row, which frame row 16 * mby + 12 needs one field
			// row further for odd mby
			int32_t addr = min(((mby + 1) >> 1) + 1, ctx->t.pic_height_in_mbs >> 1) * width;
			await_frame_progress(ctx, slot, addr);
			await_frame_progress(ctx, slot + FIELD_ID, addr);
		}
	} else {
		await_frame_progress(ctx, slot, min(((mby + 1) << ctx->t.field_pic_flag), ctx->t.pic_height_in_mbs << ctx->t.field_pic_flag) * width);
	}
}

static always_inline i16x8 sixtapHV(i16x8 a, i16x8 b, i16x8 c, i16x8 d, i16x8 e, i16x8 f) {
	i16x8 af = a + f;
	i16x8 be = b + e;
	i16x8 cd = c + d;
	// reason: this sum reaches 33,150 on extreme samples; where it saturates the
	// result is clipped to 0 or 255 anyway, so saturating keeps it exact
	return ((adds16((af - be) >> 2, cd - be)) >> 2) + cd;
}

#if SIMD == SSE
	static const i8x16 mul15 = {1, -5, 1, -5, 1, -5, 1, -5, 1, -5, 1, -5, 1, -5, 1, -5};
	static const i8x16 mul20 = {20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20};
	static const i8x16 mul51 = {-5, 1, -5, 1, -5, 1, -5, 1, -5, 1, -5, 1, -5, 1, -5, 1};
	#define shrrpus16(a, b, i) packus16(((i16x8)(a) + (1 << (i - 1))) >> i, ((i16x8)(b) + (1 << (i - 1))) >> i)
	#define zipmd64(a, b) (i32x4)_mm_shuffle_ps((__m128)(a), (__m128)(b), _MM_SHUFFLE(2, 1, 2, 1))
	static always_inline u8x16 maddshrL(u8x16 q, u8x16 p, i8x16 w, i8x16 _, i16x8 o, i64x2 wd) {
		i16x8 x0 = _mm_sra_epi16(adds16(maddubs(ziplo8(q, p), w), o), wd);
		i16x8 x1 = _mm_sra_epi16(adds16(maddubs(ziphi8(q, p), w), o), wd);
		return packus16(x0, x1);
	}
	static always_inline u8x16 maddshrC16(u8x16 q, u8x16 p, i8x16 wCb, i8x16 wCr, i8x16 _, i8x16 __, i16x8 oCb, i16x8 oCr, i64x2 wd) {
		i16x8 x0 = _mm_sra_epi16(adds16(maddubs(ziplo8(q, p), wCb), oCb), wd);
		i16x8 x1 = _mm_sra_epi16(adds16(maddubs(ziphi8(q, p), wCr), oCr), wd);
		return packus16(x0, x1);
	}
	static always_inline u8x16 maddshrC8(u8x16 q, u8x16 p, i8x16 w, i8x16 _, i16x8 o, i64x2 wd) {
		i16x8 x0 = _mm_sra_epi16(adds16(maddubs(ziplo8(q, p), w), o), wd);
		i16x8 x1 = _mm_sra_epi16(adds16(maddubs(ziphi8(q, p), w), o), wd);
		return packus16(x0, x1);
	}
	static always_inline i8x16 maddshrC4(u8x16 q, u8x16 p, i8x16 w, i8x16 _, i16x8 o, i64x2 wd) {
		i16x8 a = _mm_sra_epi16(adds16(maddubs(ziplo8(q, p), w), o), wd);
		return packus16(a, a);
	}
	static always_inline u16x8 maddABCD(u8x16 ab, u8x16 cd, i8x16 shuf, u8x16 AB, u8x16 CD) {
		return maddubs(shuffle(ab, shuf), AB) + maddubs(shuffle(cd, shuf), CD);
	}
	static always_inline i16x8 sixtapVlo(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i8x16 ab = ziplo8(a, b);
		i8x16 cd = ziplo8(c, d);
		i8x16 ef = ziplo8(e, f);
		return maddubs(ab, mul15) + maddubs(cd, mul20) + maddubs(ef, mul51);
	}
	static always_inline i16x8 sixtapVhi(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i8x16 ab = ziphi8(a, b);
		i8x16 cd = ziphi8(c, d);
		i8x16 ef = ziphi8(e, f);
		return maddubs(ab, mul15) + maddubs(cd, mul20) + maddubs(ef, mul51);
	}
	static always_inline i16x8 sixtapH4(u8x16 l0, u8x16 l1) {
		i8x16 a = ziplo8(l0, shr128(l0, 1));
		i8x16 b = ziplo8(l1, shr128(l1, 1));
		i8x16 c = ziplo64(a, b);
		i8x16 d = zipmd64(a, b);
		i8x16 e = ziphi64(a, b);
		return maddubs(c, mul15) + maddubs(d, mul20) + maddubs(e, mul51);
	}
	static always_inline i16x8 sixtapH8(u8x16 a) {
		i8x16 a1 = shr128(a, 1);
		i8x16 ab = ziplo8(a, a1);
		i8x16 ij = ziphi8(a, a1);
		i8x16 cd = shrd128(ab, ij, 4);
		i8x16 ef = shrd128(ab, ij, 8);
		return maddubs(ab, mul15) + maddubs(cd, mul20) + maddubs(ef, mul51);
	}
	#define SIXTAPH16(res0, res1, l0, lG)\
		i16x8 _##res0 = maddubs(l0, mul15) + maddubs(shrd128(l0, lG, 2), mul20) + maddubs(shrd128(l0, lG, 4), mul51);\
		i16x8 _##res1 = maddubs(shrd128(l0, lG, 1), mul15) + maddubs(shrd128(l0, lG, 3), mul20) + maddubs(shrd128(l0, lG, 5), mul51);\
		i16x8 res0 = ziplo16(_##res0, _##res1);\
		i16x8 res1 = ziphi16(_##res0, _##res1);
#elif SIMD == NEON
	static const i16x8 mul205 = {20, -5};
	#ifdef __aarch64__
		static const i8x16 shuf_zipmd64 = {4, 5, 6, 7, 8, 9, 10, 11, 20, 21, 22, 23, 24, 25, 26, 27};
		#define maddhi8u16(a, b, c) (u16x8)vmlal_high_u8(a, b, c)
		#define mlalane16(a, b, v, i) (i16x8)vmlaq_laneq_s16(a, b, v, i)
		#define mullane16(a, v, i) (i16x8)vmulq_laneq_s16(a, v, i)
		#define shrrpus16(a, b, i) (u8x16)vqrshrun_high_n_s16(vqrshrun_n_s16(a, i), b, i)
		#define zipmd64(a, b) (i32x4)vqtbl2q_s8((int8x16x2_t){a, b}, shuf_zipmd64)
		static always_inline i16x8 sixtapH4(u8x16 l0, u8x16 l1) {
			int8x16x2_t x = {l0, l1};
			i8x16 af = vqtbl2q_s8(x, (i8x16){0, 5, 1, 6, 2, 7, 3, 8, 16, 21, 17, 22, 18, 23, 19, 24});
			i8x16 be = vqtbl2q_s8(x, (i8x16){1, 4, 2, 5, 3, 6, 4, 7, 17, 20, 18, 21, 19, 22, 20, 23});
			i8x16 cd = vqtbl2q_s8(x, (i8x16){2, 3, 3, 4, 4, 5, 5, 6, 18, 19, 19, 20, 20, 21, 21, 22});
			return mlalane16(mlalane16(vpaddlq_u8(af), vpaddlq_u8(cd), mul205, 0), vpaddlq_u8(be), mul205, 1);
		}
	#else
		#define maddhi8u16(a, b, c) (u16x8)vmlal_u8(a, vget_high_u8(b), vget_high_u8(c))
		#define mlalane16(a, b, v, i) (i16x8)vmlaq_lane_s16(a, b, __builtin_choose_expr((i) < 4, vget_low_s16(v), vget_high_s16(v)), (i) & 3)
		#define mullane16(a, v, i) (i16x8)vmulq_lane_s16(a, __builtin_choose_expr((i) < 4, vget_low_s16(v), vget_high_s16(v)), (i) & 3)
		#define shrrpus16(a, b, i) (u8x16)vcombine_u8(vqrshrun_n_s16(a, i), vqrshrun_n_s16(b, i))
		static always_inline i8x16 zipmd64(i8x16 a, i8x16 b) {return vcombine_s8(vext_s8(vget_low_s8(a), vget_high_s8(a), 4), vext_s8(vget_low_s8(b), vget_high_s8(b), 4));}
		static always_inline i16x8 sixtapH4(u8x16 l0, u8x16 l1) {
			i8x8 saf = {0, 5, 1, 6, 2, 7, 3, 8};
			i8x8 sbe = {1, 4, 2, 5, 3, 6, 4, 7};
			i8x8 scd = {2, 3, 3, 4, 4, 5, 5, 6};
			int8x8x2_t x0 = {vget_low_s8(l0), vget_high_s8(l0)};
			int8x8x2_t x1 = {vget_low_s8(l1), vget_high_s8(l1)};
			i8x16 af = vcombine_s8(vtbl2_s8(x0, saf), vtbl2_s8(x1, saf));
			i8x16 be = vcombine_s8(vtbl2_s8(x0, sbe), vtbl2_s8(x1, sbe));
			i8x16 cd = vcombine_s8(vtbl2_s8(x0, scd), vtbl2_s8(x1, scd));
			return mlalane16(mlalane16(vpaddlq_u8(af), vpaddlq_u8(cd), mul205, 0), vpaddlq_u8(be), mul205, 1);
		}
	#endif
	static always_inline u8x16 maddshrL(u8x16 q, u8x16 p, i16x8 w, i16x8 _, i16x8 o, i16x8 wd) {
		i16x8 a = mullane16(cvtlo8u16(q), w, 0);
		i16x8 b = mullane16(cvthi8u16(q), w, 0);
		// accumulating before offset cannot overflow (see formula 8-298 in spec)
		i16x8 c = vqaddq_s16(mlalane16(a, cvtlo8u16(p), w, 1), o);
		i16x8 d = vqaddq_s16(mlalane16(b, cvthi8u16(p), w, 1), o);
		return packus16(vshlq_s16(c, wd), vshlq_s16(d, wd));
	}
	static always_inline i8x16 maddshrC16(u8x16 q, u8x16 p, i16x8 w, i16x8 _, i16x8 __, i16x8 ___, i16x8 oCb, i16x8 oCr, i16x8 wd) {
		i16x8 a = mullane16(cvtlo8u16(q), w, 0);
		i16x8 b = mullane16(cvthi8u16(q), w, 2);
		i16x8 c = vqaddq_s16(mlalane16(a, cvtlo8u16(p), w, 1), oCb);
		i16x8 d = vqaddq_s16(mlalane16(b, cvthi8u16(p), w, 3), oCr);
		return packus16(vshlq_s16(c, wd), vshlq_s16(d, wd));
	}
	static always_inline i8x16 maddshrC8(u8x16 q, u8x16 p, i16x8 wq, i16x8 wp, i16x8 o, i16x8 wd) {
		i16x8 a = vmulq_s16(cvtlo8u16(q), wq);
		i16x8 b = vmulq_s16(cvthi8u16(q), wq);
		i16x8 c = vshlq_s16(vqaddq_s16(vmlaq_s16(a, cvtlo8u16(p), wp), o), wd);
		i16x8 d = vshlq_s16(vqaddq_s16(vmlaq_s16(b, cvthi8u16(p), wp), o), wd);
		return packus16(c, d);
	}
	static always_inline i8x16 maddshrC4(u8x16 q, u8x16 p, i16x8 wq, i16x8 wp, i16x8 o, i16x8 wd) {
		i16x8 a = vmulq_s16(cvtlo8u16(q), wq);
		i16x8 b = vshlq_s16(vqaddq_s16(vmlaq_s16(a, cvtlo8u16(p), wp), o), wd);
		return vcombine_u8(vqmovun_s16(b), (i8x8){});
	}
	static always_inline u16x8 maddABCD(u8x16 ab, u8x16 cd, i8x16 shuf, u8x16 AB, u8x16 CD) {
		i8x16 x0 = shuffle(ab, shuf);
		i8x16 x1 = shuffle(cd, shuf);
		i16x8 x2 = maddhi8u16(vmull_u8(vget_low_u8(x0), vget_low_u8(AB)), x0, AB);
		i16x8 x3 = maddhi8u16(vmull_u8(vget_low_u8(x1), vget_low_u8(CD)), x1, CD);
		return x2 + x3;
	}
	static always_inline i16x8 sixtapVlo(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i16x8 af = vaddl_u8(vget_low_u8(a), vget_low_u8(f));
		i16x8 be = vaddl_u8(vget_low_u8(b), vget_low_u8(e));
		i16x8 cd = vaddl_u8(vget_low_u8(c), vget_low_u8(d));
		return mlalane16(mlalane16(af, cd, mul205, 0), be, mul205, 1);
	}
	static always_inline i16x8 sixtapVhi(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i16x8 af = cvtaddhi8u16(a, f);
		i16x8 be = cvtaddhi8u16(b, e);
		i16x8 cd = cvtaddhi8u16(c, d);
		return mlalane16(mlalane16(af, cd, mul205, 0), be, mul205, 1);
	}
	static always_inline i16x8 sixtapH8(u8x16 a) {
		return sixtapVlo(a, shr128(a, 1), shr128(a, 2), shr128(a, 3), shr128(a, 4), shr128(a, 5));
	}
	#define SIXTAPH16(res0, res1, l0, lG)\
		i8x16 _##l0##1 = shrd128(l0, lG, 1);\
		i8x16 _##l0##2 = shrd128(l0, lG, 2);\
		i8x16 _##l0##3 = shrd128(l0, lG, 3);\
		i8x16 _##l0##4 = shrd128(l0, lG, 4);\
		i8x16 _##l0##5 = shrd128(l0, lG, 5);\
		i16x8 res0 = sixtapVlo(l0, _##l0##1, _##l0##2, _##l0##3, _##l0##4, _##l0##5);\
		i16x8 res1 = sixtapVhi(l0, _##l0##1, _##l0##2, _##l0##3, _##l0##4, _##l0##5);
#elif SIMD == WASM
	#define shrrpus16(a, b, i) packus16(((i16x8)(a) + (1 << (i - 1))) >> i, ((i16x8)(b) + (1 << (i - 1))) >> i)
	#define zipmd64(a, b) (i32x4)wasm_i32x4_shuffle(a, b, 1, 2, 5, 6)
	static always_inline u8x16 maddshrL(u8x16 q, u8x16 p, i16x8 w0, i16x8 w1, i16x8 o, int wd) {
		i16x8 a = wasm_i16x8_add_sat(cvtlo8u16(q) * w0 + cvtlo8u16(p) * w1, o);
		i16x8 b = wasm_i16x8_add_sat(cvthi8u16(q) * w0 + cvthi8u16(p) * w1, o);
		return packus16(wasm_i16x8_shr(a, wd), wasm_i16x8_shr(b, wd));
	}
	static always_inline u8x16 maddshrC16(u8x16 q, u8x16 p, i16x8 w0, i16x8 w1, i16x8 w2, i16x8 w3, i16x8 oCb, i16x8 oCr, int wd) {
		i16x8 a = wasm_i16x8_add_sat(cvtlo8u16(q) * w0 + cvtlo8u16(p) * w1, oCb);
		i16x8 b = wasm_i16x8_add_sat(cvthi8u16(q) * w2 + cvthi8u16(p) * w3, oCr);
		return packus16(wasm_i16x8_shr(a, wd), wasm_i16x8_shr(b, wd));
	}
	static always_inline i8x16 maddshrC8(u8x16 q, u8x16 p, i16x8 wq, i16x8 wp, i16x8 o, int wd) {
		i16x8 a = wasm_i16x8_add_sat(cvtlo8u16(q) * wq + cvtlo8u16(p) * wp, o);
		i16x8 b = wasm_i16x8_add_sat(cvthi8u16(q) * wq + cvthi8u16(p) * wp, o);
		return packus16(wasm_i16x8_shr(a, wd), wasm_i16x8_shr(b, wd));
	}
	static always_inline i8x16 maddshrC4(u8x16 q, u8x16 p, i16x8 wq, i16x8 wp, i16x8 o, int wd) {
		i16x8 a = wasm_i16x8_shr(wasm_i16x8_add_sat(cvtlo8u16(q) * wq + cvtlo8u16(p) * wp, o), wd);
		return packus16(a, a);
	}
	static always_inline u16x8 maddABCD(u8x16 ab, u8x16 cd, i8x16 shuf, u8x16 AB, u8x16 CD) {
		u8x16 sab = shuffle(ab, shuf);
		u8x16 scd = shuffle(cd, shuf);
		u16x8 aA = wasm_u16x8_extmul_low_u8x16(sab, AB);
		u16x8 bB = wasm_u16x8_extmul_high_u8x16(sab, AB);
		u16x8 cC = wasm_u16x8_extmul_low_u8x16(scd, CD);
		u16x8 dD = wasm_u16x8_extmul_high_u8x16(scd, CD);
		return aA + bB + cC + dD;
	}
	static always_inline i16x8 sixtapVlo(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i16x8 af = wasm_u16x8_extadd_pairwise_u8x16(ziplo8(a, f));
		i16x8 be = wasm_u16x8_extadd_pairwise_u8x16(ziplo8(b, e));
		i16x8 cd = wasm_u16x8_extadd_pairwise_u8x16(ziplo8(c, d));
		return af - be * 5 + cd * 20;
	}
	static always_inline i16x8 sixtapVhi(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i16x8 af = wasm_u16x8_extadd_pairwise_u8x16(ziphi8(a, f));
		i16x8 be = wasm_u16x8_extadd_pairwise_u8x16(ziphi8(b, e));
		i16x8 cd = wasm_u16x8_extadd_pairwise_u8x16(ziphi8(c, d));
		return af - be * 5 + cd * 20;
	}
	static always_inline i16x8 sixtapH4(u8x16 l0, u8x16 l1) {
		// Ideal version to restore when TurboFan properly handles the loading of shuffle constants
		// i8x16 af = wasm_i8x16_shuffle(l0, l1, 0, 5, 1, 6, 2, 7, 3, 8, 16, 21, 17, 22, 18, 23, 19, 24);
		// i8x16 be = wasm_i8x16_shuffle(l0, l1, 1, 4, 2, 5, 3, 6, 4, 7, 17, 20, 18, 21, 19, 22, 20, 23);
		// i8x16 cd = wasm_i8x16_shuffle(l0, l1, 2, 3, 3, 4, 4, 5, 5, 6, 18, 19, 19, 20, 20, 21, 21, 22);
		i8x16 af = ziplo8(ziplo32(l0, l1), ziplo32(shr128(l0, 5), shr128(l1, 5)));
		i8x16 be = ziplo8(ziplo32(shr128(l0, 1), shr128(l1, 1)), ziplo32(shr128(l0, 4), shr128(l1, 4)));
		i8x16 cd = ziplo8(ziplo32(shr128(l0, 2), shr128(l1, 2)), ziplo32(shr128(l0, 3), shr128(l1, 3)));
		i16x8 x1 = wasm_u16x8_extadd_pairwise_u8x16(af);
		i16x8 x5 = wasm_u16x8_extadd_pairwise_u8x16(be);
		i16x8 x20 = wasm_u16x8_extadd_pairwise_u8x16(cd);
		return x1 - x5 * 5 + x20 * 20;
	}
	static always_inline i16x8 sixtapH8(u8x16 a) {
		i8x16 af = ziplo8(a, shr128(a, 5));
		i8x16 be = ziplo8(shr128(a, 1), shr128(a, 4));
		i8x16 cd = ziplo8(shr128(a, 2), shr128(a, 3));
		i16x8 x1 = wasm_u16x8_extadd_pairwise_u8x16(af);
		i16x8 x5 = wasm_u16x8_extadd_pairwise_u8x16(be);
		i16x8 x20 = wasm_u16x8_extadd_pairwise_u8x16(cd);
		return x1 - x5 * 5 + x20 * 20;
	}
	#define SIXTAPH16(res0, res1, l0, lG)\
		i8x16 _##l0##1 = shrd128(l0, lG, 1);\
		i8x16 _##l0##2 = shrd128(l0, lG, 2);\
		i8x16 _##l0##3 = shrd128(l0, lG, 3);\
		i8x16 _##l0##4 = shrd128(l0, lG, 4);\
		i8x16 _##l0##5 = shrd128(l0, lG, 5);\
		i16x8 res0 = sixtapVlo(l0, _##l0##1, _##l0##2, _##l0##3, _##l0##4, _##l0##5);\
		i16x8 res1 = sixtapVhi(l0, _##l0##1, _##l0##2, _##l0##3, _##l0##4, _##l0##5);
#elif SIMD == CLANG
	#define shrrpus16(a, b, i) packus16(((i16x8)(a) + (1 << (i - 1))) >> i, ((i16x8)(b) + (1 << (i - 1))) >> i)
	#define zipmd64(a, b) __builtin_shufflevector((i32x4)(a), (i32x4)(b), 1, 2, 5, 6)
	static inline u8x16 maddshrL(u8x16 q, u8x16 p, i16x8 wq, i16x8 wp, i16x8 o, i16x8 wd) {
		i16x8 a = cvtlo8u16(q) * wq + cvtlo8u16(p) * wp;
		i16x8 b = cvthi8u16(q) * wq + cvthi8u16(p) * wp;
		return packus16(adds16(a, o) >> wd, adds16(b, o) >> wd);
	}
	static inline u8x16 maddshrC16(u8x16 q, u8x16 p, i16x8 w0, i16x8 w1, i16x8 w2, i16x8 w3, i16x8 oCb, i16x8 oCr, i16x8 wd) {
		i16x8 a = cvtlo8u16(q) * w0 + cvtlo8u16(p) * w1;
		i16x8 b = cvthi8u16(q) * w2 + cvthi8u16(p) * w3;
		return packus16(adds16(a, oCb) >> wd, adds16(b, oCr) >> wd);
	}
	#define maddshrC8 maddshrL
	static inline i8x16 maddshrC4(u8x16 q, u8x16 p, i16x8 wq, i16x8 wp, i16x8 o, i16x8 wd) {
		i16x8 a = adds16(cvtlo8u16(q) * wq + cvtlo8u16(p) * wp, o) >> wd;
		return packus16(a, a);
	}
	static inline u16x8 maddABCD(u8x16 ab, u8x16 cd, i8x16 shuf, u8x16 AB, u8x16 CD) {
		u8x16 sab = shuffle(ab, shuf);
		u8x16 scd = shuffle(cd, shuf);
		// we could pre-expand AB/CD ahead of this function, but CLANG backend is not critical
		u16x8 aA = cvtlo8u16(sab) * cvtlo8u16(AB);
		u16x8 bB = cvthi8u16(sab) * cvthi8u16(AB);
		u16x8 cC = cvtlo8u16(scd) * cvtlo8u16(CD);
		u16x8 dD = cvthi8u16(scd) * cvthi8u16(CD);
		return aA + bB + cC + dD;
	}
	static inline i16x8 sixtapVlo(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i16x8 af = cvtlo8u16(a) + cvtlo8u16(f);
		i16x8 be = cvtlo8u16(b) + cvtlo8u16(e);
		i16x8 cd = cvtlo8u16(c) + cvtlo8u16(d);
		return af - be * 5 + cd * 20;
	}
	static inline i16x8 sixtapVhi(u8x16 a, u8x16 b, u8x16 c, u8x16 d, u8x16 e, u8x16 f) {
		i16x8 af = cvthi8u16(a) + cvthi8u16(f);
		i16x8 be = cvthi8u16(b) + cvthi8u16(e);
		i16x8 cd = cvthi8u16(c) + cvthi8u16(d);
		return af - be * 5 + cd * 20;
	}
	static inline i16x8 sixtapH4(u8x16 l0, u8x16 l1) {
		u8x16 af = __builtin_shufflevector(l0, l1, 0, 1, 2, 3, 16, 17, 18, 19, 5, 6, 7, 8, 21, 22, 23, 24);
		u8x16 be = __builtin_shufflevector(l0, l1, 1, 2, 3, 4, 17, 18, 19, 20, 4, 5, 6, 7, 20, 21, 22, 23);
		u8x16 cd = __builtin_shufflevector(l0, l1, 2, 3, 4, 5, 18, 19, 20, 21, 3, 4, 5, 6, 19, 20, 21, 22);
		i16x8 AF = cvtlo8u16(af) + cvthi8u16(af);
		i16x8 BE = cvtlo8u16(be) + cvthi8u16(be);
		i16x8 CD = cvtlo8u16(cd) + cvthi8u16(cd);
		return AF - BE * 5 + CD * 20;
	}
	static inline i16x8 sixtapH8(u8x16 a) {
		u16x8 lo = cvtlo8u16(a);
		u16x8 hi = cvthi8u16(a);
		i16x8 af = lo + (u16x8)shrd128(lo, hi, 10);
		i16x8 be = (u16x8)shrd128(lo, hi, 2) + (u16x8)shrd128(lo, hi, 8);
		i16x8 cd = (u16x8)shrd128(lo, hi, 4) + (u16x8)shrd128(lo, hi, 6);
		return af - be * 5 + cd * 20;
	}
	#define SIXTAPH16(res0, res1, l0, lG)\
		u16x8 l0##lo = cvtlo8u16(l0);\
		u16x8 l0##md = cvthi8u16(l0);\
		u16x8 l0##hi = cvtlo8u16(lG);\
		i16x8 l0##af0 = l0##lo + (u16x8)shrd128(l0##lo, l0##md, 10);\
		i16x8 l0##be0 = (u16x8)shrd128(l0##lo, l0##md, 2) + (u16x8)shrd128(l0##lo, l0##md, 8);\
		i16x8 l0##cd0 = (u16x8)shrd128(l0##lo, l0##md, 4) + (u16x8)shrd128(l0##lo, l0##md, 6);\
		i16x8 l0##af1 = l0##md + (u16x8)shrd128(l0##md, l0##hi, 10);\
		i16x8 l0##be1 = (u16x8)shrd128(l0##md, l0##hi, 2) + (u16x8)shrd128(l0##md, l0##hi, 8);\
		i16x8 l0##cd1 = (u16x8)shrd128(l0##md, l0##hi, 4) + (u16x8)shrd128(l0##md, l0##hi, 6);\
		i16x8 res0 = l0##af0 - l0##be0 * 5 + l0##cd0 * 20;\
		i16x8 res1 = l0##af1 - l0##be1 * 5 + l0##cd1 * 20;
#endif

enum {
	INTER_4xH_QPEL_00,
	INTER_4xH_QPEL_10,
	INTER_4xH_QPEL_20,
	INTER_4xH_QPEL_30,
	INTER_4xH_QPEL_01,
	INTER_4xH_QPEL_11,
	INTER_4xH_QPEL_21,
	INTER_4xH_QPEL_31,
	INTER_4xH_QPEL_02,
	INTER_4xH_QPEL_12,
	INTER_4xH_QPEL_22,
	INTER_4xH_QPEL_32,
	INTER_4xH_QPEL_03,
	INTER_4xH_QPEL_13,
	INTER_4xH_QPEL_23,
	INTER_4xH_QPEL_33,
	
	INTER_8xH_QPEL_00,
	INTER_8xH_QPEL_10,
	INTER_8xH_QPEL_20,
	INTER_8xH_QPEL_30,
	INTER_8xH_QPEL_01,
	INTER_8xH_QPEL_11,
	INTER_8xH_QPEL_21,
	INTER_8xH_QPEL_31,
	INTER_8xH_QPEL_02,
	INTER_8xH_QPEL_12,
	INTER_8xH_QPEL_22,
	INTER_8xH_QPEL_32,
	INTER_8xH_QPEL_03,
	INTER_8xH_QPEL_13,
	INTER_8xH_QPEL_23,
	INTER_8xH_QPEL_33,
	
	INTER_16xH_QPEL_00,
	INTER_16xH_QPEL_10,
	INTER_16xH_QPEL_20,
	INTER_16xH_QPEL_30,
	INTER_16xH_QPEL_01,
	INTER_16xH_QPEL_11,
	INTER_16xH_QPEL_21,
	INTER_16xH_QPEL_31,
	INTER_16xH_QPEL_02,
	INTER_16xH_QPEL_12,
	INTER_16xH_QPEL_22,
	INTER_16xH_QPEL_32,
	INTER_16xH_QPEL_03,
	INTER_16xH_QPEL_13,
	INTER_16xH_QPEL_23,
	INTER_16xH_QPEL_33,
};



/**
 * Blending a prediction into dst, which only uses the weighted formula when
 * actual weights are signaled: a single prediction is stored as is and the
 * default bi-prediction is the rounded average. These give the same samples as
 * the weighted formula with the default weights, at a fraction of its cost.
 * kind is constant over each block, so the compiler unswitches the loops on it
 * and drops the loads of dst for kind 0.
 */
enum { BLEND_COPY, BLEND_AVG, BLEND_WEIGHTED };
#define blendL(kind, q, p, w0, w1, o, wd) ((kind) == BLEND_COPY ? (i8x16)(p) : (kind) == BLEND_AVG ? (i8x16)avgu8(q, p) : (i8x16)maddshrL(q, p, w0, w1, o, wd))
#define blendC16(kind, q, p, w0, w1, w2, w3, oCb, oCr, wd) ((kind) == BLEND_COPY ? (i8x16)(p) : (kind) == BLEND_AVG ? (i8x16)avgu8(q, p) : (i8x16)maddshrC16(q, p, w0, w1, w2, w3, oCb, oCr, wd))
#define blendC8(kind, q, p, w0, w1, o, wd) ((kind) == BLEND_COPY ? (i8x16)(p) : (kind) == BLEND_AVG ? (i8x16)avgu8(q, p) : (i8x16)maddshrC8(q, p, w0, w1, o, wd))
#define blendC4(kind, q, p, w0, w1, o, wd) ((kind) == BLEND_COPY ? (i8x16)(p) : (kind) == BLEND_AVG ? (i8x16)avgu8(q, p) : (i8x16)maddshrC4(q, p, w0, w1, o, wd))

/**
 * Inter 4x{4/8} prediction takes a 9x{9/13} matrix of 8/16bit luma samples as
 * input, and outputs a 4x{4/8} matrix in memory.
 * Loads are generally done by 8x1 matrices denoted as lRC in the code (R=row,
 * C=left column), or 4x2 matrices denoted as mRC. We may read 7 bytes past the
 * end of the buffer, which is fine since macroblock data follows pixel planes
 * in memory. Also functions follow ffmpeg's naming convention with qpelXY
 * (instead of qpelRC).
 *
 * Inter 8x{4/8/16} prediction takes a 13x{9/13/21} matrix and outputs a
 * 8x{4/8/16} matrix in memory.
 * This is actually simpler than 4xH since we always work on 8x1 lines, so we
 * need less shuffling tricks. The entire input matrix being too big to fit in
 * registers, we compute values from top to bottom and keep intermediate
 * results between iterations. We compute 2 lines at the same time to fill up
 * dual issue pipelines, but it could be reduced to 1 to reduce binary size.
 * 
 * Inter 16x{8/16} takes a 21x{13/21} matrix and outputs a 16x{8/16} matrix in
 * memory.
 * There the biggest challenge is register pressure, so we count on compilers
 * to spill/reload on stack. All functions were designed with 16 available
 * registers in mind, for older chips there will just be more spills.
 * 
 * The following approaches were tried for implementing the filters:
 * _ pmadd four rows with [1,-5,20,20,-5,1,0,0,0], [0,1,-5,20,20,-5,1,0,0],
 *   [0,0,1,-5,20,20,-5,1,0] and [0,0,0,1,-5,20,20,-5,1], then phadd and shift
 *   them to get a horizontally-filtered 4x4 matrix. While this is short and
 *   easy to read, both pmadd and phadd are slow even on later architectures.
 * _ doing the 2D filter by accumulating 4x4 matrices by coefficient (out of
 *   1,-5,20,25,-100,400), then summing and shifting them down to a 4x4 result.
 *   Although fun to code, this was not very clever and needed a lot of live
 *   registers at any time (thus many stack spills).
 * _ computing half-sample interpolations first and averaging them in qpel
 *   code. While it used very little code, it incurred a lot of reads/writes
 *   of temporary data and wasted many redundant operations.
 * _ making 4x4 filters jump to residual with their values in registers, to
 *   spare some packing/unpacking and writes/reads. However it was incompatible
 *   with variable-height filters, and the latter was deemed more advantageous
 *   for architectural simplicity.
 * _ reading each 9-byte row with two pmovzxbw, then obtaining every mRC with
 *   shufps (still used in QPEL_12_32). However it often resulted in two reads
 *   per row, which may be prohibitive if outside of cache.
 * _ splitting horizontal filters in 3 to maddubs then add (instead of hadd),
 *   when the equivalent code using shifts used at least 4 more shuffles
 *   (roughly the latency penalty from using maddubs).
 * _ merging the 16 qpel positions into 6 cases and refining the results inside
 *   each case with precomputed select masks, to reduce the binary size from
 *   24k to 10k.
 *
 * While it is impossible for functions to return multiple values in multiple
 * registers (stupid ABI), we cannot put redundant loads in functions and have
 * to duplicate a lot of code. The same goes for sixtap functions, which would
 * force all live vector registers on stack if not inlined.
 */
static void decode_inter_luma(int mode, int kind, int h, size_t sstride, const uint8_t * restrict src2, size_t dstride, uint8_t * restrict dst, i16x8 wod) {
	#if SIMD == SSE
		i8x16 w0 = broadcast16(wod, 0);
		i8x16 w1 = w0;
		u64x2 wd = (u64x2)wod << 16 >> 48;
	#elif SIMD == NEON
		i16x8 w0 = cvtlo8s16(wod);
		i16x8 w1 = w0;
		i16x8 wd = -broadcast16(wod, 2);
	#elif SIMD == WASM
		i16x8 wod16 = cvtlo8s16(wod);
		i16x8 w0 = broadcast16(wod16, 0);
		i16x8 w1 = broadcast16(wod16, 1);
		int wd = wod[2];
	#elif SIMD == CLANG
		i16x8 wod16 = cvtlo8s16(wod);
		i16x8 w0 = broadcast16(wod16, 0);
		i16x8 w1 = broadcast16(wod16, 1);
		i16x8 wd = broadcast16(wod, 2);
	#endif
	i16x8 o = broadcast16(wod, 1);
	i8x16 m0 = set8(-(0xd888 >> (mode & 15) & 1));
	i8x16 m1 = set8(-(0xa504 >> (mode & 15) & 1));
	i8x16 shufx = (i8x16){2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17} - m0;
	const uint8_t * restrict src0 = src2 - 2;
	DECL_SSTRIDE(sstride);
	DECL_DSTRIDE(dstride);
	
	switch (mode) {
	default: __builtin_unreachable();
	
	case INTER_4xH_QPEL_00:
		do {
			i32x4 p = loadu32x4(SADDR(src2, 0), SADDR(src2, 1), SADDR(src2, 2), SADDR(src2, 3));
			i32x4 q = loada32x4(DADDR(dst,  0), DADDR(dst,  1), DADDR(dst,  2), DADDR(dst,  3));
			i32x4 r = blendL(kind, q, p, w0, w1, o, wd);
			*(int32_t *)DADDR(dst,  0) = r[0];
			*(int32_t *)DADDR(dst,  1) = r[1];
			*(int32_t *)DADDR(dst,  2) = r[2];
			*(int32_t *)DADDR(dst,  3) = r[3];
			dst = DADDR(dst,  4);
			src2 = SADDR(src2, 4);
		} while (h -= 4);
		return;
	
	case INTER_4xH_QPEL_10:
	case INTER_4xH_QPEL_20:
	case INTER_4xH_QPEL_30:
		do {
			i8x16 l2 = loadu128(SADDR(src0,  0));
			i8x16 l3 = loadu128(SADDR(src0,  1));
			i8x16 l4 = loadu128(SADDR(src0,  2));
			i8x16 l5 = loadu128(SADDR(src0,  3)); /* overreads 7 bytes */
			i16x8 h01 = shrrpus16(sixtapH4(l2, l3), sixtapH4(l4, l5), 5);
			i8x16 s0 = shuffle(ziplo64(l2, l3), shufx);
			i8x16 s1 = shuffle(ziplo64(l4, l5), shufx);
			i8x16 s = unziplo32(s0, s1);
			i32x4 q = loada32x4(DADDR(dst,  0), DADDR(dst,  1), DADDR(dst,  2), DADDR(dst,  3));
			i32x4 r = blendL(kind, q, avgu8(ifelse_mask(m1, h01, s), h01), w0, w1, o, wd);
			*(int32_t *)DADDR(dst,  0) = r[0];
			*(int32_t *)DADDR(dst,  1) = r[1];
			*(int32_t *)DADDR(dst,  2) = r[2];
			*(int32_t *)DADDR(dst,  3) = r[3];
			dst = DADDR(dst,  4);
			src0 = SADDR(src0, 4);
		} while (h -= 4);
		return;
	
	case INTER_4xH_QPEL_01:
	case INTER_4xH_QPEL_02:
	case INTER_4xH_QPEL_03: {
		i8x16 m02 = loadu32x4(SADDR(src2, -2), SADDR(src2, -1), SADDR(src2,  0), SADDR(src2,  1));
		i8x16 m12 = shrd128(m02, loadu32(SADDR(src2,  2)), 4);
		do {
			src2 = SADDR(src2, 4);
			i8x16 m52 = loadu32x4(SADDR(src2, -1), SADDR(src2,  0), SADDR(src2,  1), SADDR(src2,  2));
			i8x16 m22 = shrd128(m12, m52, 4);
			i8x16 m32 = shrd128(m12, m52, 8);
			i8x16 m42 = shrd128(m12, m52, 12);
			i16x8 v0 = sixtapVlo(m02, m12, m22, m32, m42, m52);
			i16x8 v1 = sixtapVhi(m02, m12, m22, m32, m42, m52);
			i8x16 v01 = shrrpus16(v0, v1, 5);
			i8x16 s = ifelse_mask(m1, v01, ifelse_mask(m0, m32, m22));
			i32x4 q = loada32x4(DADDR(dst,  0), DADDR(dst,  1), DADDR(dst,  2), DADDR(dst,  3));
			i32x4 r = blendL(kind, q, avgu8(s, v01), w0, w1, o, wd);
			*(int32_t *)DADDR(dst,  0) = r[0];
			*(int32_t *)DADDR(dst,  1) = r[1];
			*(int32_t *)DADDR(dst,  2) = r[2];
			*(int32_t *)DADDR(dst,  3) = r[3];
			m02 = m42, m12 = m52;
			dst = DADDR(dst,  4);
		} while (h -= 4);
		} return;
	
	case INTER_4xH_QPEL_11:
	case INTER_4xH_QPEL_31:
	case INTER_4xH_QPEL_13:
	case INTER_4xH_QPEL_33: {
		i8x16 l0 = loadu128(SADDR(src0, -2));
		i8x16 l1 = loadu128(SADDR(src0, -1));
		i8x16 l2 = loadu128(SADDR(src0,  0));
		i8x16 l3 = loadu128(SADDR(src0,  1));
		i8x16 l4 = loadu128(SADDR(src0,  2));
		do {
			src0 = SADDR(src0, 4);
			i8x16 l5 = loadu128(SADDR(src0, -1));
			i8x16 l6 = loadu128(SADDR(src0,  0));
			i8x16 l7 = loadu128(SADDR(src0,  1));
			i8x16 l8 = loadu128(SADDR(src0,  2));
			i8x16 l02 = shuffle(l0, shufx);
			i8x16 l12 = shuffle(l1, shufx);
			i8x16 l22 = shuffle(l2, shufx);
			i8x16 l32 = shuffle(l3, shufx);
			i8x16 l42 = shuffle(l4, shufx);
			i8x16 l52 = shuffle(l5, shufx);
			i8x16 l62 = shuffle(l6, shufx);
			i8x16 l72 = shuffle(l7, shufx);
			i8x16 l82 = shuffle(l8, shufx);
			i8x16 m02 = ziplo32(l02, l12);
			i8x16 m12 = ziplo32(l12, l22);
			i8x16 m22 = ziplo32(l22, l32);
			i8x16 m32 = ziplo32(l32, l42);
			i8x16 m42 = ziplo32(l42, l52);
			i8x16 m52 = ziplo32(l52, l62);
			i8x16 m62 = ziplo32(l62, l72);
			i8x16 m72 = ziplo32(l72, l82);
			i16x8 v0 = sixtapVlo(m02, m12, m22, m32, m42, m52);
			i16x8 v1 = sixtapVlo(m22, m32, m42, m52, m62, m72);
			i8x16 v01 = shrrpus16(v0, v1, 5);
			i16x8 h0 = sixtapH4(ifelse_mask(m1, l3, l2), ifelse_mask(m1, l4, l3));
			i16x8 h1 = sixtapH4(ifelse_mask(m1, l5, l4), ifelse_mask(m1, l6, l5));
			i8x16 s = avgu8(v01, shrrpus16(h0, h1, 5));
			i32x4 q = loada32x4(DADDR(dst,  0), DADDR(dst,  1), DADDR(dst,  2), DADDR(dst,  3));
			i32x4 r = blendL(kind, q, s, w0, w1, o, wd);
			*(int32_t *)DADDR(dst,  0) = r[0];
			*(int32_t *)DADDR(dst,  1) = r[1];
			*(int32_t *)DADDR(dst,  2) = r[2];
			*(int32_t *)DADDR(dst,  3) = r[3];
			l0 = l4, l1 = l5, l2 = l6, l3 = l7, l4 = l8;
			dst = DADDR(dst,  4);
		} while (h -= 4);
		} return;
	
	case INTER_4xH_QPEL_12:
	case INTER_4xH_QPEL_32: {
		i8x16 l0 = loadu128(SADDR(src0, -2));
		i8x16 l1 = loadu128(SADDR(src0, -1));
		i8x16 l2 = loadu128(SADDR(src0,  0));
		i8x16 l3 = loadu128(SADDR(src0,  1));
		i8x16 l4 = loadu128(SADDR(src0,  2));
		do {
			src0 = SADDR(src0, 4);
			i8x16 l5 = loadu128(SADDR(src0, -1));
			i8x16 l6 = loadu128(SADDR(src0,  0));
			i8x16 l7 = loadu128(SADDR(src0,  1));
			i8x16 l8 = loadu128(SADDR(src0,  2));
			i8x16 r0 = ziplo16(ziphi8(l0, l1), ziphi8(l2, l3));
			i8x16 r1 = ziplo16(ziphi8(l4, l5), ziphi8(l6, l7));
			i64x2 r2 = {((i64x2)ziplo32(r0, r1))[0], ((i64x2)l8)[1]};
			i16x8 v08 = sixtapH8(r2);
			i16x8 v00 = sixtapVlo(l0, l1, l2, l3, l4, l5);
			i16x8 v10 = sixtapVlo(l1, l2, l3, l4, l5, l6);
			i16x8 v20 = sixtapVlo(l2, l3, l4, l5, l6, l7);
			i16x8 v30 = sixtapVlo(l3, l4, l5, l6, l7, l8);
			i16x8 v01 = shrd128(v00, v08, 2);
			i16x8 v11 = shrd128(v10, shr128(v08, 2), 2);
			i16x8 v21 = shrd128(v20, shr128(v08, 4), 2);
			i16x8 v31 = shrd128(v30, shr128(v08, 6), 2);
			i16x8 m00 = ziplo64(v00, v10);
			i16x8 m01 = ziplo64(v01, v11);
			i16x8 m02 = zipmd64(v00, v10);
			i16x8 m03 = zipmd64(v01, v11);
			i16x8 m04 = ziphi64(v00, v10);
			i16x8 m05 = ziphi64(v01, v11);
			i16x8 m20 = ziplo64(v20, v30);
			i16x8 m21 = ziplo64(v21, v31);
			i16x8 m22 = zipmd64(v20, v30);
			i16x8 m23 = zipmd64(v21, v31);
			i16x8 m24 = ziphi64(v20, v30);
			i16x8 m25 = ziphi64(v21, v31);
			i16x8 vh0 = sixtapHV(m00, m01, m02, m03, m04, m05);
			i16x8 vh1 = sixtapHV(m20, m21, m22, m23, m24, m25);
			i8x16 vh = shrrpus16(vh0, vh1, 6);
			i8x16 s = shrrpus16(ifelse_mask(m0, m03, m02), ifelse_mask(m0, m23, m22), 5);
			i32x4 q = loada32x4(DADDR(dst,  0), DADDR(dst,  1), DADDR(dst,  2), DADDR(dst,  3));
			i32x4 r = blendL(kind, q, avgu8(s, vh), w0, w1, o, wd);
			*(int32_t *)DADDR(dst,  0) = r[0];
			*(int32_t *)DADDR(dst,  1) = r[1];
			*(int32_t *)DADDR(dst,  2) = r[2];
			*(int32_t *)DADDR(dst,  3) = r[3];
			l0 = l4, l1 = l5, l2 = l6, l3 = l7, l4 = l8;
			dst = DADDR(dst,  4);
		} while (h -= 4);
		} return;
	
	case INTER_4xH_QPEL_21:
	case INTER_4xH_QPEL_22:
	case INTER_4xH_QPEL_23: {
		i8x16 l0 = loadu128(SADDR(src0, -2));
		i8x16 l1 = loadu128(SADDR(src0, -1));
		i8x16 l2 = loadu128(SADDR(src0,  0));
		i8x16 l3 = loadu128(SADDR(src0,  1));
		i8x16 l4 = loadu128(SADDR(src0,  2));
		i16x8 h0 = sixtapH4(l0, l1);
		i16x8 h2 = sixtapH4(l2, l3);
		i16x8 h3 = sixtapH4(l3, l4);
		do {
			src0 = SADDR(src0, 4);
			i8x16 l5 = loadu128(SADDR(src0, -1));
			i8x16 l6 = loadu128(SADDR(src0,  0));
			i8x16 l7 = loadu128(SADDR(src0,  1));
			i8x16 l8 = loadu128(SADDR(src0,  2));
			i16x8 h5 = sixtapH4(l5, l6);
			i16x8 h7 = sixtapH4(l7, l8);
			i16x8 h1 = shrd128(h0, h2, 8);
			i16x8 h4 = shrd128(h3, h5, 8);
			i16x8 h6 = shrd128(h5, h7, 8);
			i16x8 hv0 = sixtapHV(h0, h1, h2, h3, h4, h5);
			i16x8 hv1 = sixtapHV(h2, h3, h4, h5, h6, h7);
			i8x16 hv = shrrpus16(hv0, hv1, 6);
			i8x16 s = shrrpus16(ifelse_mask(m0, h3, h2), ifelse_mask(m0, h5, h4), 5);
			i32x4 q = loada32x4(DADDR(dst,  0), DADDR(dst,  1), DADDR(dst,  2), DADDR(dst,  3));
			i32x4 r = blendL(kind, q, avgu8(ifelse_mask(m1, hv, s), hv), w0, w1, o, wd);
			*(int32_t *)DADDR(dst,  0) = r[0];
			*(int32_t *)DADDR(dst,  1) = r[1];
			*(int32_t *)DADDR(dst,  2) = r[2];
			*(int32_t *)DADDR(dst,  3) = r[3];
			h0 = h4, h2 = h6, h3 = h7;
			dst = DADDR(dst,  4);
		} while (h -= 4);
		} return;
	
	case INTER_8xH_QPEL_00:
		do {
			i8x16 p0 = loadu64x2(SADDR(src2,  0), SADDR(src2,  1));
			i8x16 p1 = loadu64x2(SADDR(src2,  2), SADDR(src2,  3));
			i8x16 q0 = loadu64x2(DADDR(dst,  0), DADDR(dst,  1));
			i8x16 q1 = loadu64x2(DADDR(dst,  2), DADDR(dst,  3));
			i64x2 r0 = blendL(kind, q0, p0, w0, w1, o, wd);
			i64x2 r1 = blendL(kind, q1, p1, w0, w1, o, wd);
			*(int64_t *)DADDR(dst,  0) = r0[0];
			*(int64_t *)DADDR(dst,  1) = r0[1];
			*(int64_t *)DADDR(dst,  2) = r1[0];
			*(int64_t *)DADDR(dst,  3) = r1[1];
			src2 = SADDR(src2, 4);
			dst = DADDR(dst,  4);
		} while (h -= 4);
		return;
	
	case INTER_8xH_QPEL_10:
	case INTER_8xH_QPEL_20:
	case INTER_8xH_QPEL_30:
		do {
			i8x16 l0 = loadu128(SADDR(src0,  0)); /* overreads 3 bytes */
			i8x16 l1 = loadu128(SADDR(src0,  1));
			i8x16 h01 = shrrpus16(sixtapH8(l0), sixtapH8(l1), 5);
			i8x16 s = ziplo64(shuffle(l0, shufx), shuffle(l1, shufx));
			i8x16 q = loada64x2(DADDR(dst,  0), DADDR(dst,  1));
			i64x2 r = blendL(kind, q, avgu8(ifelse_mask(m1, h01, s), h01), w0, w1, o, wd);
			*(int64_t *)DADDR(dst,  0) = r[0];
			*(int64_t *)DADDR(dst,  1) = r[1];
			src0 = SADDR(src0,  2);
			dst = DADDR(dst,  2);
		} while (h -= 2);
		return;
	
	case INTER_8xH_QPEL_01:
	case INTER_8xH_QPEL_02:
	case INTER_8xH_QPEL_03: {
		i16x8 l0 = loadu64(SADDR(src2, -2));
		i16x8 l1 = loadu64(SADDR(src2, -1));
		i16x8 l2 = loadu64(SADDR(src2,  0));
		i16x8 l3 = loadu64(SADDR(src2,  1));
		i16x8 l4 = loadu64(SADDR(src2,  2));
		do {
			src2 = SADDR(src2, 2);
			i16x8 l5 = loadu64(SADDR(src2,  1));
			i16x8 l6 = loadu64(SADDR(src2,  2));
			i16x8 v0 = sixtapVlo(l0, l1, l2, l3, l4, l5);
			i16x8 v1 = sixtapVlo(l1, l2, l3, l4, l5, l6);
			i8x16 v01 = shrrpus16(v0, v1, 5);
			i8x16 s = ifelse_mask(m0, ziplo64(l3, l4), ziplo64(l2, l3));
			i8x16 q = loada64x2(DADDR(dst,  0), DADDR(dst,  1));
			i64x2 r = blendL(kind, q, avgu8(ifelse_mask(m1, v01, s), v01), w0, w1, o, wd);
			*(int64_t *)DADDR(dst,  0) = r[0];
			*(int64_t *)DADDR(dst,  1) = r[1];
			l0 = l2, l1 = l3, l2 = l4, l3 = l5, l4 = l6;
			dst = DADDR(dst,  2);
		} while (h -= 2);
		} return;
	
	case INTER_8xH_QPEL_11:
	case INTER_8xH_QPEL_31:
	case INTER_8xH_QPEL_13:
	case INTER_8xH_QPEL_33: {
		i16x8 l02 = shuffle(loadu128(SADDR(src0, -2)), shufx);
		i16x8 l12 = shuffle(loadu128(SADDR(src0, -1)), shufx);
		i8x16 l2 = loadu128(SADDR(src0,  0));
		i8x16 l3 = loadu128(SADDR(src0,  1));
		i8x16 l4 = loadu128(SADDR(src0,  2));
		do {
			src0 = SADDR(src0,  2);
			i8x16 l5 = loadu128(SADDR(src0,  1));
			i8x16 l6 = loadu128(SADDR(src0,  2));
			i16x8 l22 = shuffle(l2, shufx);
			i16x8 l32 = shuffle(l3, shufx);
			i16x8 l42 = shuffle(l4, shufx);
			i16x8 l52 = shuffle(l5, shufx);
			i16x8 l62 = shuffle(l6, shufx);
			i16x8 v0 = sixtapVlo(l02, l12, l22, l32, l42, l52);
			i16x8 v1 = sixtapVlo(l12, l22, l32, l42, l52, l62);
			i8x16 v01 = shrrpus16(v0, v1, 5);
			i16x8 h0 = sixtapH8(ifelse_mask(m1, l3, l2));
			i16x8 h1 = sixtapH8(ifelse_mask(m1, l4, l3));
			i8x16 s = avgu8(v01, shrrpus16(h0, h1, 5));
			i8x16 q = loada64x2(DADDR(dst,  0), DADDR(dst,  1));
			i64x2 r = blendL(kind, q, s, w0, w1, o, wd);
			*(int64_t *)DADDR(dst,  0) = r[0];
			*(int64_t *)DADDR(dst,  1) = r[1];
			l02 = l22, l12 = l32, l2 = l4, l3 = l5;
			l4 = l6;
			dst = DADDR(dst,  2);
		} while (h -= 2);
		} return;
	
	case INTER_8xH_QPEL_12:
	case INTER_8xH_QPEL_32: {
		i8x16 l0 = loadu128(SADDR(src0, -2));
		i8x16 l1 = loadu128(SADDR(src0, -1));
		i8x16 l2 = loadu128(SADDR(src0,  0));
		i8x16 l3 = loadu128(SADDR(src0,  1));
		i8x16 l4 = loadu128(SADDR(src0,  2));
		do {
			src0 = SADDR(src0,  2);
			i8x16 l5 = loadu128(SADDR(src0,  1));
			i8x16 l6 = loadu128(SADDR(src0,  2));
			i16x8 x00 = sixtapVlo(l0, l1, l2, l3, l4, l5);
			i16x8 x10 = sixtapVlo(l1, l2, l3, l4, l5, l6);
			i16x8 x08 = sixtapVhi(l0, l1, l2, l3, l4, l5);
			i16x8 x18 = sixtapVhi(l1, l2, l3, l4, l5, l6);
			i16x8 x01 = shrd128(x00, x08, 2);
			i16x8 x11 = shrd128(x10, x18, 2);
			i16x8 x02 = shrd128(x00, x08, 4);
			i16x8 x12 = shrd128(x10, x18, 4);
			i16x8 x03 = shrd128(x00, x08, 6);
			i16x8 x13 = shrd128(x10, x18, 6);
			i16x8 x04 = shrd128(x00, x08, 8);
			i16x8 x14 = shrd128(x10, x18, 8);
			i16x8 x05 = shrd128(x00, x08, 10);
			i16x8 x15 = shrd128(x10, x18, 10);
			i16x8 vh0 = sixtapHV(x00, x01, x02, x03, x04, x05);
			i16x8 vh1 = sixtapHV(x10, x11, x12, x13, x14, x15);
			i8x16 vh = shrrpus16(vh0, vh1, 6);
			i8x16 s = shrrpus16(ifelse_mask(m0, x03, x02), ifelse_mask(m0, x13, x12), 5);
			i8x16 q = loada64x2(DADDR(dst,  0), DADDR(dst,  1));
			i64x2 r = blendL(kind, q, avgu8(vh, s), w0, w1, o, wd);
			*(int64_t *)DADDR(dst,  0) = r[0];
			*(int64_t *)DADDR(dst,  1) = r[1];
			l0 = l2, l1 = l3, l2 = l4, l3 = l5, l4 = l6;
			dst = DADDR(dst,  2);
		} while (h -= 2);
		} return;
	
	case INTER_8xH_QPEL_21:
	case INTER_8xH_QPEL_22:
	case INTER_8xH_QPEL_23: {
		i16x8 v0 = sixtapH8(loadu128(SADDR(src0, -2)));
		i16x8 v1 = sixtapH8(loadu128(SADDR(src0, -1)));
		i16x8 v2 = sixtapH8(loadu128(SADDR(src0,  0)));
		i16x8 v3 = sixtapH8(loadu128(SADDR(src0,  1)));
		i16x8 v4 = sixtapH8(loadu128(SADDR(src0,  2)));
		do {
			src0 = SADDR(src0,  2);
			i8x16 v5 = sixtapH8(loadu128(SADDR(src0,  1)));
			i8x16 v6 = sixtapH8(loadu128(SADDR(src0,  2)));
			i16x8 hv0 = sixtapHV(v0, v1, v2, v3, v4, v5);
			i16x8 hv1 = sixtapHV(v1, v2, v3, v4, v5, v6);
			i8x16 hv = shrrpus16(hv0, hv1, 6);
			i8x16 s = shrrpus16(ifelse_mask(m0, v3, v2), ifelse_mask(m0, v4, v3), 5);
			i8x16 q = loada64x2(DADDR(dst,  0), DADDR(dst,  1));
			i64x2 r = blendL(kind, q, avgu8(ifelse_mask(m1, hv, s), hv), w0, w1, o, wd);
			*(int64_t *)DADDR(dst,  0) = r[0];
			*(int64_t *)DADDR(dst,  1) = r[1];
			v0 = v2, v1 = v3, v2 = v4, v3 = v5, v4 = v6;
			dst = DADDR(dst,  2);
		} while (h -= 2);
		} return;
	
	case INTER_16xH_QPEL_00:
		do {
			*(i8x16 *)DADDR(dst,  0) = blendL(kind, *(i8x16 *)DADDR(dst,  0), loadu128(SADDR(src2,  0)), w0, w1, o, wd);
			*(i8x16 *)DADDR(dst,  1) = blendL(kind, *(i8x16 *)DADDR(dst,  1), loadu128(SADDR(src2,  1)), w0, w1, o, wd);
			*(i8x16 *)DADDR(dst,  2) = blendL(kind, *(i8x16 *)DADDR(dst,  2), loadu128(SADDR(src2,  2)), w0, w1, o, wd);
			*(i8x16 *)DADDR(dst,  3) = blendL(kind, *(i8x16 *)DADDR(dst,  3), loadu128(SADDR(src2,  3)), w0, w1, o, wd);
			src2 = SADDR(src2, 4);
			dst = DADDR(dst,  4);
		} while (h -= 4);
		return;
	
	case INTER_16xH_QPEL_10:
	case INTER_16xH_QPEL_20:
	case INTER_16xH_QPEL_30:
		do {
			i8x16 l0 = loadu128(src0     );
			i8x16 lG = loadu64(src0 + 16); /* overreads 3 bytes */
			SIXTAPH16(h0, h8, l0, lG);
			i8x16 h01 = shrrpus16(h0, h8, 5);
			i8x16 s = ifelse_mask(m1, h01, shuffle2(l0, lG, shufx));
			*(i8x16 *)dst = blendL(kind, *(i8x16 *)dst, avgu8(s, h01), w0, w1, o, wd);
			src0 = SADDR(src0,  1);
			dst = DADDR(dst,  1);
		} while (h -= 1);
		return;
	
	case INTER_16xH_QPEL_01:
	case INTER_16xH_QPEL_02:
	case INTER_16xH_QPEL_03: {
		i8x16 l0 = loadu128(SADDR(src2, -2));
		i8x16 l1 = loadu128(SADDR(src2, -1));
		i8x16 l2 = loadu128(SADDR(src2,  0));
		i8x16 l3 = loadu128(SADDR(src2,  1));
		i8x16 l4 = loadu128(SADDR(src2,  2));
		do {
			src2 = SADDR(src2,  1);
			i8x16 l5 = loadu128(SADDR(src2,  2));
			i16x8 v0 = sixtapVlo(l0, l1, l2, l3, l4, l5);
			i16x8 v8 = sixtapVhi(l0, l1, l2, l3, l4, l5);
			i8x16 v01 = shrrpus16(v0, v8, 5);
			i8x16 s = ifelse_mask(m1, v01, ifelse_mask(m0, l3, l2));
			*(i8x16 *)dst = blendL(kind, *(i8x16 *)dst, avgu8(s, v01), w0, w1, o, wd);
			l0 = l1, l1 = l2, l2 = l3, l3 = l4, l4 = l5;
			dst = DADDR(dst,  1);
		} while (h -= 1);
		} return;
	
	case INTER_16xH_QPEL_11:
	case INTER_16xH_QPEL_31:
	case INTER_16xH_QPEL_13:
	case INTER_16xH_QPEL_33: {
		const uint8_t * restrict srcG = src0 + 16;
		i8x16 l02 = shuffle2(loadu128(SADDR(src0, -2)), loadu64(SADDR(srcG, -2)), shufx);
		i8x16 l12 = shuffle2(loadu128(SADDR(src0, -1)), loadu64(SADDR(srcG, -1)), shufx);
		i8x16 l20 = loadu128(SADDR(src0,  0));
		i8x16 l2G = loadu64(SADDR(srcG,  0));
		i8x16 l30 = loadu128(SADDR(src0,  1));
		i8x16 l3G = loadu64(SADDR(srcG,  1));
		i8x16 l40 = loadu128(SADDR(src0,  2));
		i8x16 l4G = loadu64(SADDR(srcG,  2));
		do {
			src0 = SADDR(src0,  1);
			srcG = SADDR(srcG,  1);
			i8x16 l50 = loadu128(SADDR(src0,  2));
			i8x16 l5G = loadu64(SADDR(srcG,  2));
			i8x16 l22 = shuffle2(l20, l2G, shufx);
			i8x16 l32 = shuffle2(l30, l3G, shufx);
			i8x16 l42 = shuffle2(l40, l4G, shufx);
			i8x16 l52 = shuffle2(l50, l5G, shufx);
			i16x8 v0 = sixtapVlo(l02, l12, l22, l32, l42, l52);
			i16x8 v1 = sixtapVhi(l02, l12, l22, l32, l42, l52);
			i8x16 v01 = shrrpus16(v0, v1, 5);
			i8x16 s0 = ifelse_mask(m1, l30, l20);
			i8x16 s1 = ifelse_mask(m1, l3G, l2G);
			SIXTAPH16(h0, h1, s0, s1);
			i8x16 h01 = shrrpus16(h0, h1, 5);
			*(i8x16 *)dst = blendL(kind, *(i8x16 *)dst, avgu8(v01, h01), w0, w1, o, wd);
			l02 = l12, l12 = l22;
			l20 = l30, l2G = l3G, l30 = l40, l3G = l4G, l40 = l50, l4G = l5G;
			dst = DADDR(dst,  1);
		} while (h -= 1);
		} return;
	
	case INTER_16xH_QPEL_12:
	case INTER_16xH_QPEL_32: {
		const uint8_t * restrict srcG = src0 + 16;
		i8x16 l00 = loadu128(SADDR(src0, -2));
		i16x8 l0G = loadu64(SADDR(srcG, -2));
		i8x16 l10 = loadu128(SADDR(src0, -1));
		i16x8 l1G = loadu64(SADDR(srcG, -1));
		i8x16 l20 = loadu128(SADDR(src0,  0));
		i16x8 l2G = loadu64(SADDR(srcG,  0));
		i8x16 l30 = loadu128(SADDR(src0,  1));
		i16x8 l3G = loadu64(SADDR(srcG,  1));
		i8x16 l40 = loadu128(SADDR(src0,  2));
		i16x8 l4G = loadu64(SADDR(srcG,  2));
		do {
			src0 = SADDR(src0,  1);
			srcG = SADDR(srcG,  1);
			i8x16 l50 = loadu128(SADDR(src0,  2));
			i16x8 l5G = loadu64(SADDR(srcG,  2));
			i16x8 v0 = sixtapVlo(l00, l10, l20, l30, l40, l50);
			i16x8 v8 = sixtapVhi(l00, l10, l20, l30, l40, l50);
			i16x8 vG = sixtapVlo(l0G, l1G, l2G, l3G, l4G, l5G);
			i16x8 v1 = shrd128(v0, v8, 2);
			i16x8 v2 = shrd128(v0, v8, 4);
			i16x8 v3 = shrd128(v0, v8, 6);
			i16x8 v4 = shrd128(v0, v8, 8);
			i16x8 v5 = shrd128(v0, v8, 10);
			i16x8 vh0 = sixtapHV(v0, v1, v2, v3, v4, v5);
			i16x8 v9 = shrd128(v8, vG, 2);
			i16x8 vA = shrd128(v8, vG, 4);
			i16x8 vB = shrd128(v8, vG, 6);
			i16x8 vC = shrd128(v8, vG, 8);
			i16x8 vD = shrd128(v8, vG, 10);
			i16x8 vh1 = sixtapHV(v8, v9, vA, vB, vC, vD);
			i8x16 vh = shrrpus16(vh0, vh1, 6);
			i8x16 s = shrrpus16(ifelse_mask(m0, v3, v2), ifelse_mask(m0, vB, vA), 5);
			*(i8x16 *)dst = blendL(kind, *(i8x16 *)dst, avgu8(s, vh), w0, w1, o, wd);
			l00 = l10, l10 = l20, l20 = l30, l30 = l40, l40 = l50;
			l0G = l1G, l1G = l2G, l2G = l3G, l3G = l4G, l4G = l5G;
			dst = DADDR(dst,  1);
		} while (h -= 1);
		} return;
	
	case INTER_16xH_QPEL_21:
	case INTER_16xH_QPEL_22:
	case INTER_16xH_QPEL_23: {
		const uint8_t * restrict srcG = src0 + 16;
		i8x16 l00 = loadu128(SADDR(src0, -2));
		i8x16 l0G = loadu64(SADDR(srcG, -2));
		SIXTAPH16(h00, h01, l00, l0G);
		i8x16 l10 = loadu128(SADDR(src0, -1));
		i8x16 l1G = loadu64(SADDR(srcG, -1));
		SIXTAPH16(h10, h11, l10, l1G);
		i8x16 l20 = loadu128(SADDR(src0,  0));
		i8x16 l2G = loadu64(SADDR(srcG,  0));
		SIXTAPH16(h20, h21, l20, l2G);
		i8x16 l30 = loadu128(SADDR(src0,  1));
		i8x16 l3G = loadu64(SADDR(srcG,  1));
		SIXTAPH16(h30, h31, l30, l3G);
		i8x16 l40 = loadu128(SADDR(src0,  2));
		i8x16 l4G = loadu64(SADDR(srcG,  2));
		SIXTAPH16(h40, h41, l40, l4G);
		do {
			src0 = SADDR(src0,  1);
			srcG = SADDR(srcG,  1);
			i8x16 l50 = loadu128(SADDR(src0,  2));
			i8x16 l5G = loadu64(SADDR(srcG,  2));
			SIXTAPH16(h50, h51, l50, l5G);
			i16x8 hv0 = sixtapHV(h00, h10, h20, h30, h40, h50);
			i16x8 hv1 = sixtapHV(h01, h11, h21, h31, h41, h51);
			i8x16 hv = shrrpus16(hv0, hv1, 6);
			i8x16 s = shrrpus16(ifelse_mask(m0, h30, h20), ifelse_mask(m0, h31, h21), 5);
			*(i8x16 *)dst = blendL(kind, *(i8x16 *)dst, avgu8(ifelse_mask(m1, hv, s), hv), w0, w1, o, wd);
			h00 = h10, h01 = h11;
			h10 = h20, h11 = h21;
			h20 = h30, h21 = h31;
			h30 = h40, h31 = h41;
			h40 = h50, h41 = h51;
			dst = DADDR(dst,  1);
		} while (h -= 1);
		} return;
	}
}



/**
 * Combined Cb & Cr inter chroma prediction
 * 
 * dstride and sstride are half the strides of src and dst chroma planes.
 */
static void decode_inter_chroma(int kind, int integer, int w, int h, size_t sstride, const uint8_t *src, size_t dstride, uint8_t *dst, i8x16 ABCD, i16x8 wod) {
	#if SIMD == SSE
		i8x16 AB = broadcast16(ABCD, 0);
		i8x16 CD = broadcast16(ABCD, 1);
		u64x2 wd = (u64x2)wod >> 48;
	#elif SIMD == NEON || SIMD == WASM || SIMD == CLANG
		i8x16 AB = shrd128(broadcast8(ABCD, 0), broadcast8(ABCD, 1), 8);
		i8x16 CD = shrd128(broadcast8(ABCD, 2), broadcast8(ABCD, 3), 8);
		i16x8 wo16 = cvthi8s16(wod);
		#if SIMD == NEON
			i16x8 wd = -broadcast16(wod, 3);
		#elif SIMD == WASM
			int wd = wod[3];
		#elif SIMD == CLANG
			i16x8 wd = broadcast16(wod, 3);
		#endif
	#endif
	i8x16 wo8 = ziphi16(wod, wod);
	DECL_SSTRIDE(sstride);
	DECL_DSTRIDE(dstride);
	
	if (w == 16) {
		#if SIMD == SSE
			i8x16 shuf = {0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8};
			i8x16 w0 = broadcast32(wo8, 0), w1 = broadcast32(wo8, 1), w2 = w0, w3 = w0;
		#elif SIMD == NEON
			i8x16 shuf = {0, 1, 2, 3, 4, 5, 6, 7, 1, 2, 3, 4, 5, 6, 7, 8};
			i16x8 w0 = wo16, w1 = wo16, w2 = wo16, w3 = wo16;
		#elif SIMD == WASM || SIMD == CLANG
			i8x16 shuf = {0, 1, 2, 3, 4, 5, 6, 7, 1, 2, 3, 4, 5, 6, 7, 8};
			i16x8 w0 = broadcast16(wo16, 0);
			i16x8 w1 = broadcast16(wo16, 1);
			i16x8 w2 = broadcast16(wo16, 2);
			i16x8 w3 = broadcast16(wo16, 3);
		#endif
		i16x8 oCb = broadcast32(wo8, 2);
		i16x8 oCr = broadcast32(wo8, 3);
		i8x16 l0 = loadu128(SADDR(src,  0));
		i8x16 l1 = loadu128(SADDR(src,  1));
		do {
			src = SADDR(src,  2);
			i8x16 l2 = loadu128(SADDR(src,  0));
			i8x16 l3 = loadu128(SADDR(src,  1));
			// an integer vector (most of them) only copies the Cb and Cr rows
			i8x16 p = integer ? (i8x16)ziplo64(l0, l1) :
				(i8x16)shrrpu16(maddABCD(l0, l2, shuf, AB, CD), maddABCD(l1, l3, shuf, AB, CD), 6);
			i8x16 q = loada64x2(DADDR(dst,  0), DADDR(dst,  1));
			i64x2 v = blendC16(kind, q, p, w0, w1, w2, w3, oCb, oCr, wd);
			*(int64_t *)DADDR(dst,  0) = v[0];
			*(int64_t *)DADDR(dst,  1) = v[1];
			dst = DADDR(dst,  2);
			l0 = l2, l1 = l3;
		} while (h -= 2);
		
	} else if (w == 8) {
		#if SIMD == SSE
			i8x16 shuf = {0, 1, 1, 2, 2, 3, 3, 4, 8, 9, 9, 10, 10, 11, 11, 12};
			i8x16 w0 = ziplo32(wo8, wo8);
			i8x16 w1 = w0;
		#elif SIMD == NEON || SIMD == WASM || SIMD == CLANG
			i8x16 shuf = {0, 1, 2, 3, 8, 9, 10, 11, 1, 2, 3, 4, 9, 10, 11, 12};
			i16x8 v0 = ziplo16(wo16, wo16);
			i16x8 w0 = trnlo32(v0, v0);
			i16x8 w1 = trnhi32(v0, v0);
		#endif
		i16x8 o = ziphi32(wo8, wo8);
		i8x16 l0 = loadu64x2(SADDR(src,  0), SADDR(src,  1));
		src = SADDR(src,  2);
		do {
			i8x16 l1 = loadu64x2(SADDR(src,  0), SADDR(src,  1));
			i8x16 l2 = loadu64x2(SADDR(src,  2), SADDR(src,  3));
			i16x8 x0 = maddABCD(l0, l1, shuf, AB, CD);
			i16x8 x1 = maddABCD(l1, l2, shuf, AB, CD);
			i8x16 p = shrrpu16(x0, x1, 6);
			i8x16 q = loada32x4(DADDR(dst,  0), DADDR(dst,  1), DADDR(dst,  2), DADDR(dst,  3));
			i32x4 v = blendC8(kind, q, p, w0, w1, o, wd);
			*(int32_t *)DADDR(dst,  0) = v[0];
			*(int32_t *)DADDR(dst,  1) = v[1];
			*(int32_t *)DADDR(dst,  2) = v[2];
			*(int32_t *)DADDR(dst,  3) = v[3];
			src = SADDR(src,  4);
			dst = DADDR(dst,  4);
			l0 = l2;
		} while (h -= 4);
			
	} else {
		#if SIMD == SSE
			i8x16 shuf = {0, 1, 1, 2, 4, 5, 5, 6, 8, 9, 9, 10, 12, 13, 13, 14};
			i8x16 w0 = broadcast64(wo8, 0);
			i8x16 w1 = w0;
		#elif SIMD == NEON || SIMD == WASM || SIMD == CLANG
			i8x16 shuf = {0, 1, 4, 5, 8, 9, 12, 13, 1, 2, 5, 6, 9, 10, 13, 14};
			i16x8 v0 = ziplo16(wo16, wo16);
			i16x8 w0 = unziplo32(v0, v0);
			i16x8 w1 = unziphi32(v0, v0);
		#endif
		i16x8 o = ziphi64(wo8, wo8);
		i32x4 l0 = ziplo32(loadu32(SADDR(src,  0)), loadu32(SADDR(src,  1)));
		src = SADDR(src,  2);
		do {
			i8x16 l1 = loadu32x4(SADDR(src,  0), SADDR(src,  1), SADDR(src,  2), SADDR(src,  3));
			i16x8 x0 = maddABCD(ziplo64(l0, l1), l1, shuf, AB, CD);
			i8x16 p = shrrpu16(x0, (i16x8){}, 6);
			i16x8 q = {*(int16_t *)DADDR(dst,  0), *(int16_t *)DADDR(dst,  1), *(int16_t *)DADDR(dst,  2), *(int16_t *)DADDR(dst,  3)};
			i16x8 v = blendC4(kind, q, p, w0, w1, o, wd);
			*(int16_t *)DADDR(dst,  0) = v[0];
			*(int16_t *)DADDR(dst,  1) = v[1];
			*(int16_t *)DADDR(dst,  2) = v[2];
			*(int16_t *)DADDR(dst,  3) = v[3];
			src = SADDR(src,  4);
			dst = DADDR(dst,  4);
			l0 = shr128(l1, 8);
		} while (h -= 4);
	}
}



/**
 * Explicit weighted bi-prediction (8-276) for a weight denominator of 7, which
 * the blends of decode_inter_luma and decode_inter_chroma cannot compute: the
 * weighted sum with the offsets needs 17 bits there, and the inferred weight of
 * 128 does not fit their 8-bit weights. Rarely used by real streams, hence
 * plain C on the prediction made apart (src) and the first one (dst).
 */
static void blend_wide(uint8_t *dst, size_t dstride, const uint8_t *src, size_t sstride, int w, int h, int w0, int w1, int offsets, int logWD) {
	int o = (offsets + 1) >> 1;
	for (int y = 0; y < h; y++, dst += dstride, src += sstride) {
		for (int x = 0; x < w; x++)
			dst[x] = clip3(0, 255, ((dst[x] * w0 + src[x] * w1 + (1 << logWD)) >> (logWD + 1)) + o);
	}
}
static noinline void decode_inter_wide(Edge264MvcContext *ctx, int i4x4, int x, int y, int yC, int w, int h,
	const uint8_t *src_Y, size_t sstride_Y, const uint8_t *src_C, size_t sstride_C, int refIdxX, int refIdx)
{
	// predict the second reference apart without weights (Cb and Cr rows
	// alternating, then luma), then blend it into the first one
	static const i16x8 no_weight = {pack_w(0, 1), 0, 0, 0, pack_w(0, 1), pack_w(0, 1), 0, 0};
	uint8_t pred[768] __attribute__((aligned(16))) = {}; // up to 16 rows of Cb and Cr, then 16 of luma
	int c422 = ctx->t.ChromaArrayType == 2;
	int xFrac_C = x & 7;
	int yFrac_C = yC & 7;
	i32x4 ABCD = {little_endian32(((8 - xFrac_C) | xFrac_C << 8) * ((8 - yFrac_C) | yFrac_C << 16))};
	decode_inter_chroma(BLEND_COPY, (x & 7) == 0 && yFrac_C == 0, w, h << c422, sstride_C, src_C, 16, pred, ABCD, no_weight);
	decode_inter_luma((w << 1 & 48) + (y & 3) * 4 + (x & 3), BLEND_COPY, h, sstride_Y, src_Y, 16, pred + 512, no_weight);
	uint8_t *dst_C = ctx->samples_mb[1] + (y444[i4x4] >> !c422) * ctx->t.stride[1] + (x444[i4x4] >> 1);
	uint8_t *dst_Y = ctx->samples_mb[0] + y444[i4x4] * ctx->t.stride[0] + x444[i4x4];
	for (int c = 0; c < 3; c++) {
		blend_wide(c ? dst_C + (c - 1) * ctx->t.stride_Cr : dst_Y, c ? ctx->t.stride[1] : ctx->t.stride[0],
			c ? pred + (c - 1) * 16 : pred + 512, c ? 32 : 16, c ? w >> 1 : w, c ? h >> !c422 : h,
			ctx->t.explicit_weights[c][refIdxX], ctx->t.explicit_weights[c][refIdx],
			ctx->t.explicit_offsets[c][refIdxX] + ctx->t.explicit_offsets[c][refIdx],
			c ? ctx->t.chroma_log2_weight_denom : ctx->t.luma_log2_weight_denom);
	}
}



/**
 * Prefetches the reference samples of a block, and those of the macroblocks
 * AHEAD bytes further right, which likely move alike, so that they are in cache
 * when decoded rather than when about to be read.
 *
 * As a column of 64 bytes serves several macroblocks, whose blocks mostly read
 * the same rows of it, fetched remembers the rows prefetched last in each
 * column (reference << 16 | first row), to do each once.
 */
#define PREFETCH_AHEAD 128
#define PREFETCH_ROWS 25
static always_inline void prefetch_reference(Edge264MvcContext *ctx, int i, int h, int refPic, int x, int y, int w, const uint8_t *src_Y, size_t sstride_Y, const uint8_t *src_C, size_t sstride_C, int c422) {
	int32_t *fetched = ctx->fetched[i >> 4];
	int32_t rows = (refPic << 16) + y - 2;
	unsigned slack = PREFETCH_ROWS - (h + 5);
	if ((unsigned)(rows - fetched[((x - 2) >> 6) & 63]) > slack || (unsigned)(rows - fetched[((x + w + 2) >> 6) & 63]) > slack) {
		for (int l = (h << c422) + 1; l >= 0; l--) {
			__builtin_prefetch(src_C + l * sstride_C, 0, 1);
			__builtin_prefetch(src_C + l * sstride_C + 16, 0, 1);
		}
		for (int l = -2; l < h + 3; l++) {
			__builtin_prefetch(src_Y + l * (ssize_t)sstride_Y - 2, 0, 1);
			__builtin_prefetch(src_Y + l * (ssize_t)sstride_Y + 21, 0, 1);
		}
	}
	if ((i & 15) == 0) {
		int32_t *ahead = &fetched[((x + PREFETCH_AHEAD) >> 6) & 63];
		if ((unsigned)(rows - *ahead) > PREFETCH_ROWS - 21) {
			int above = (PREFETCH_ROWS - 21) / 2;
			*ahead = rows - above;
			const uint8_t *p = src_Y - (2 + above) * (ssize_t)sstride_Y + PREFETCH_AHEAD;
			for (int l = 0; l < PREFETCH_ROWS; l++, p += sstride_Y)
				__builtin_prefetch(p, 0, 1);
			p = src_C - above * (ssize_t)sstride_C + PREFETCH_AHEAD / 2;
			for (int l = 0; l < (16 << c422) + 2 + above * 2; l++, p += sstride_C)
				__builtin_prefetch(p, 0, 1);
		}
	}
}

/**
 * Decode a single Inter block, fetching refIdx and mv at the given index in
 * memory, then computing the samples for the three color planes.
 * 
 * There are 5 weighting schemes, which we select according to this table:
 *            +------------+--------------+------------+--------------+
 *            | ref0 alone | ref0 of pair | ref1 alone | ref1 of pair |
 * +----------+------------+--------------+------------+--------------+
 * | bipred=0 | no_weight  | no_weight    | no_weight  | default2     |
 * | bipred=1 | explicit1  | no_weight    | explicit1  | explicit2    |
 * | bipred=2 | no_weight  | no_weight    | no_weight  | implicit2    |
 * +----------+------------+--------------+------------+--------------+
 */
static void noinline decode_inter(Edge264MvcContext *ctx, int i, int w, int h) {
	static int8_t shift_Y_8bit[46] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15};
	static int8_t shift_C_8bit[22] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 7, 7, 7, 7, 7, 7, 7};
	
	// load motion vector and source pointers
	int x = mb->mvs[i * 2];
	int y = mb->mvs[i * 2 + 1];
	int i8x8 = i >> 2;
	int i4x4 = i & 15;
	int refPic = mb->refPic[i8x8];
	const uint8_t *ref = ctx->t.samples_buffers[refPic];
	int xInt_Y = ctx->mbx * 16 + x444[i4x4] + (x >> 2);
	int xInt_C = ctx->mbx * 8 + (x444[i4x4] >> 1) + (x >> 3);
	int yInt_Y = ctx->mby * 16 + y444[i4x4] + (y >> 2);
	// 4:2:2 has the vertical chroma precision of luma (8-232, 8-234), given here
	// as a vector of twice the height to the 4:2:0 interpolation
	int c422 = ctx->t.ChromaArrayType == 2;
	int yC = c422 ? y * 2 : y;
	// in 4:2:0 fields, a reference field of the other parity has its chroma
	// samples a quarter sample off vertically (Table 8-10)
	if (ctx->t.field_pic_flag && !c422)
		yC += (ctx->t.bottom_field_flag - (refPic >= FIELD_ID)) * 2;
	int yInt_C = ctx->mby * ctx->t.mb_height_C + (y444[i4x4] >> !c422) + (yC >> 3);
	
	// wait until the reference rows we read are final, the bottom-most being
	// read by the 6-tap filter (chroma stays above it), plus the row after it,
	// whose first bytes the vector loads of a block at the right edge of the
	// picture read past the end of that row (and ignore), plus the 3 rows that
	// deblocking the macroblock row below may still modify
	int mby_ref = min(max(yInt_Y + h + 6, 0) >> 4, ctx->t.pic_height_in_mbs - 1);
	await_reference(ctx, refPic, mby_ref);
	if (ctx->t.px_shift) {
		hbd_decode_inter(ctx, i, w, h);
		return;
	}
	const uint8_t *src_Y = ref + xInt_Y + yInt_Y * ctx->t.stride[0];
	const uint8_t *src_C = ref + xInt_C + yInt_C * ctx->t.stride[1] + PLANE_C(&ctx->t, refPic);
	size_t sstride_Y = ctx->t.stride[0];
	size_t sstride_C = ctx->t.stride[1] >> 1;
	// print_header(ctx->d, "<k></k><v>CurrMbAddr=%d, i=%d, w=%d, h=%d, x=%d, y=%d, idx=%d, pic=%d</v>\n", ctx->CurrMbAddr, i, w, h, x, y, mb->refIdx[i8x8], mb->refPic[i8x8]);
	
	prefetch_reference(ctx, i, h, refPic, xInt_Y, yInt_Y, w, src_Y, sstride_Y, src_C, sstride_C, c422);
	
	// prediction coeffs {wY, oY, logWD_Y, logWD_C, wCb, wCr, oCb, oCr}
	i16x8 wod = {pack_w(0, 1), 0, 0, 0, pack_w(0, 1), pack_w(0, 1), 0, 0}; // no_weight
	int wide = 0;
	int refIdx = mb->refIdx[i8x8];
	int refIdxX = mb->refIdx[i8x8 ^ 4];
	if (ctx->t.pps.weighted_bipred_idc != 1) {
		if (((i8x8 - 4) | refIdxX) >= 0) {
			if (ctx->t.pps.weighted_bipred_idc == 0) { // default2
				wod = (i16x8){257, 1, 1, 1, 257, 257, 1, 1};
			} else { // implicit2
				int w1 = ctx->implicit_weights[refIdxX][refIdx] - 64;
				int p = pack_w(64 - w1, w1);
				wod = (u16x8){p, 32, 6, 6, p, p, 32, 32};
				// equal weights round as the default average: (32q+32p+32)>>6 = (q+p+1)>>1
				if (w1 == 32)
					wod = (i16x8){257, 1, 1, 1, 257, 257, 1, 1};
				// w0 or w1 will overflow if w1 is 128 or -64 (WARNING untested in conformance bitstreams)
				if (__builtin_expect((unsigned)(w1 + 63) >= 191, 0)) {
					p = pack_w(2 - (w1 >> 5), w1 >> 5);
					wod = (u16x8){p, 1, 1, 1, p, p, 1, 1};
				}
			}
		}
	} else if (refIdxX < 0) { // explicit1
		refIdx += (i8x8 & 4) * 8;
		if (__builtin_expect(ctx->t.explicit_weights[0][refIdx] < 128, 1)) {
			wod[0] = pack_w(0, ctx->t.explicit_weights[0][refIdx]);
			wod[1] = (ctx->t.explicit_offsets[0][refIdx] * 2 + 1) * (1 << ctx->t.luma_log2_weight_denom) >> 1;
			wod[2] = ctx->t.luma_log2_weight_denom;
		}
		if (__builtin_expect(ctx->t.explicit_weights[1][refIdx] < 128, 1)) {
			wod[4] = pack_w(0, ctx->t.explicit_weights[1][refIdx]);
			wod[5] = pack_w(0, ctx->t.explicit_weights[2][refIdx]);
			wod[6] = (ctx->t.explicit_offsets[1][refIdx] * 2 + 1) * (1 << ctx->t.chroma_log2_weight_denom) >> 1;
			wod[7] = (ctx->t.explicit_offsets[2][refIdx] * 2 + 1) * (1 << ctx->t.chroma_log2_weight_denom) >> 1;
			wod[3] = ctx->t.chroma_log2_weight_denom;
		}
	} else if (i8x8 >= 4) { // explicit2
		refIdx += 32;
		// at weight denominator 7 the blend is done apart, see blend_wide
		wide = ctx->t.luma_log2_weight_denom == 7 || ctx->t.chroma_log2_weight_denom == 7;
		if (!wide) {
			wod[0] = pack_w(ctx->t.explicit_weights[0][refIdxX], ctx->t.explicit_weights[0][refIdx]);
			wod[1] = ((ctx->t.explicit_offsets[0][refIdxX] + ctx->t.explicit_offsets[0][refIdx] + 1) | 1) * (1 << ctx->t.luma_log2_weight_denom);
			wod[2] = ctx->t.luma_log2_weight_denom + 1;
			wod[4] = pack_w(ctx->t.explicit_weights[1][refIdxX], ctx->t.explicit_weights[1][refIdx]);
			wod[5] = pack_w(ctx->t.explicit_weights[2][refIdxX], ctx->t.explicit_weights[2][refIdx]);
			wod[6] = ((ctx->t.explicit_offsets[1][refIdxX] + ctx->t.explicit_offsets[1][refIdx] + 1) | 1) * (1 << ctx->t.chroma_log2_weight_denom);
			wod[7] = ((ctx->t.explicit_offsets[2][refIdxX] + ctx->t.explicit_offsets[2][refIdx] + 1) | 1) * (1 << ctx->t.chroma_log2_weight_denom);
			wod[3] = ctx->t.chroma_log2_weight_denom + 1;
		}
	}
	
	i16x8 no_weight = {pack_w(0, 1), 0, 0, 0, pack_w(0, 1), pack_w(0, 1), 0, 0};
	i16x8 default2 = {257, 1, 1, 1, 257, 257, 1, 1};
	int kind = !movemask((i8x16)(wod != no_weight)) ? BLEND_COPY :
		!movemask((i8x16)(wod != default2)) ? BLEND_AVG : BLEND_WEIGHTED;
	
	// edge propagation is an annoying but beautiful piece of code
	int xWide = (x & 7) != 0;
	int yWide = (y & 7) != 0;
	// reason: compared signed, since the right bound goes negative on pictures
	// narrower than a block plus the filter taps (16 pixels wide), where an
	// unsigned comparison wrapped and skipped the edge propagation
	// The vector loads of a block at the right edge read past the end of a row,
	// into the next row of a frame, which in a field belongs to the other field,
	// maybe being decoded meanwhile: there the rows are copied as for the edges.
	int width_Y = ctx->t.pic_width_in_mbs * 16;
	int outside = xInt_Y - xWide * 2 < 0 || xInt_Y + w + xWide * 3 > width_Y ||
		yInt_Y - yWide * 2 < 0 || yInt_Y + h + yWide * 3 > ctx->t.pic_height_in_mbs * 16 ||
		(ctx->t.field_pic_flag && xInt_Y + 30 >= width_Y);
	if (__builtin_expect(outside, 0)) {
		i8x16 shuf0 = loadu128(shift_Y_8bit + 15 + clip3(-15, 0, xInt_Y - 2) + clip3(0, 15, xInt_Y + 14 - width_Y));
		i8x16 shuf1 = loadu128(shift_Y_8bit + 15 + clip3(-15, 0, xInt_Y + 14) + clip3(0, 15, xInt_Y + 30 - width_Y));
		const uint8_t *src0 = ref + clip3(0, width_Y - 16, xInt_Y - 2);
		const uint8_t *src1 = ref + clip3(0, width_Y - 16, xInt_Y + 14);
		yInt_Y -= 2;
		for (i8x16 *buf = ctx->edge_buf_v; buf < ctx->edge_buf_v + 10 + h * 2; buf += 2, yInt_Y++) {
			int c = clip3(0, ctx->t.plane_size_Y - sstride_Y, yInt_Y * sstride_Y);
			buf[0] = shuffle(loadu128(src0 + c), shuf0);
			buf[1] = shuffle(loadu128(src1 + c), shuf1);
		}
		src_Y = ctx->edge_buf + 66;
		sstride_Y = 32;
	}
	
	// chroma may read (and ignore) 1 bottom row and 1 right col out of bounds;
	// in field pictures, whose Cb and Cr rows do not alternate at a single
	// stride, the rows are always copied into edge_buf as they are there
	if (__builtin_expect(outside | ctx->t.field_pic_flag, 0)) {
		int width_C = width_Y >> 1;
		i8x16 shuf = loadu64(shift_C_8bit + 7 + clip3(-7, 0, xInt_C) + clip3(0, 7, xInt_C + 8 - width_C));
		const uint8_t *src0 = ref + clip3(0, width_C - 8, xInt_C);
		const uint8_t *src1 = ref + clip3(0, width_C - 1, xInt_C + 8);
		int row_C = ctx->t.stride[1];
		for (int j = 0; j <= h >> !c422; j++, yInt_C++) {
			int cb = PLANE_C(&ctx->t, refPic) + clip3(0, ctx->t.plane_size_C - row_C, yInt_C * row_C);
			int cr = ctx->t.stride_Cr + cb;
			// reads are split in 2 to support 8px-wide frames
			ctx->edge_buf_l[j * 4 + 84] = ((i64x2)shuffle(loadu64(src0 + cb), shuf))[0];
			ctx->edge_buf[j * 32 + 680] = *(src1 + cb);
			ctx->edge_buf_l[j * 4 + 86] = ((i64x2)shuffle(loadu64(src0 + cr), shuf))[0];
			ctx->edge_buf[j * 32 + 696] = *(src1 + cr);
		}
		sstride_C = 16;
		src_C = ctx->edge_buf + 672;
	}
	
	if (__builtin_expect(wide, 0)) {
		decode_inter_wide(ctx, i4x4, x, y, yC, w, h, src_Y, sstride_Y, src_C, sstride_C, refIdxX, refIdx);
		return;
	}
	
	// chroma prediction comes first since it can be inlined
	uint8_t *dst_C = ctx->samples_mb[1] + (y444[i4x4] >> !c422) * ctx->t.stride[1] + (x444[i4x4] >> 1);
	size_t dstride_C = ctx->t.stride[1] >> 1;
	int xFrac_C = x & 7;
	int yFrac_C = yC & 7;
	i32x4 ABCD = {little_endian32(((8 - xFrac_C) | xFrac_C << 8) * ((8 - yFrac_C) | yFrac_C << 16))};
	if (__builtin_expect(ctx->t.field_pic_flag, 0)) {
		// in field pictures, predict into rows that alternate as in frames
		uint8_t pred[256] __attribute__((aligned(16)));
		int rows = h >> !c422, n = w >> 1;
		for (int r = 0; r < rows; r++) {
			memcpy(pred + r * 16, dst_C + r * ctx->t.stride[1], n);
			memcpy(pred + r * 16 + 8, dst_C + ctx->t.stride_Cr + r * ctx->t.stride[1], n);
		}
		decode_inter_chroma(kind, (x & 7) == 0 && yFrac_C == 0, w, h << c422, sstride_C, src_C, 8, pred, ABCD, wod);
		for (int r = 0; r < rows; r++) {
			memcpy(dst_C + r * ctx->t.stride[1], pred + r * 16, n);
			memcpy(dst_C + ctx->t.stride_Cr + r * ctx->t.stride[1], pred + r * 16 + 8, n);
		}
	} else {
		decode_inter_chroma(kind, (x & 7) == 0 && yFrac_C == 0, w, h << c422, sstride_C, src_C, dstride_C, dst_C, ABCD, wod);
	}
	
	// tail jump to luma prediction
	int xFrac_Y = x & 3;
	int yFrac_Y = y & 3;
	size_t dstride_Y = ctx->t.stride[0];
	uint8_t *dst_Y = ctx->samples_mb[0] + y444[i4x4] * dstride_Y + x444[i4x4];
	decode_inter_luma((w << 1 & 48) + yFrac_Y * 4 + xFrac_Y, kind, h, sstride_Y, src_Y, dstride_Y, dst_Y, wod);
}
