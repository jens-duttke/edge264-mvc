#include "edge264mvc_internal.h"

#if SIMD == SSE
	#define addsu8(a, b) (u8x16)_mm_adds_epu8(a, b)
	#define packabd16(a, b, c, d) (u8x16)abs8(packs16(_mm_subs_epi16(a, b), _mm_subs_epi16(c, d)))
#elif SIMD == NEON
	#ifdef __aarch64__
		#define packabd16(a, b, c, d) vqmovn_high_u16(vqmovn_u16(vabdq_s16(a, b)), vabdq_s16(c, d))
		#define addsui8(a, b) (u8x16)vsqaddq_u8(a, b)
		#define subsui8(a, b) (u8x16)vsqaddq_u8(a, -b) // don't use with b=-128
	#else
		#define packabd16(a, b, c, d) vcombine_u16(vqmovn_u16(vabdq_s16(a, b)), vqmovn_u16(vabdq_s16(c, d)))
		static always_inline u8x16 addsui8(u8x16 a, i8x16 b) {i8x16 zero = {}; return vqsubq_u8(vqaddq_u8(a, vmaxq_s8(b, zero)), vmaxq_s8(-b, zero));}
		static always_inline u8x16 subsui8(u8x16 a, i8x16 b) {i8x16 zero = {}; return vqaddq_u8(vqsubq_u8(a, vmaxq_s8(b, zero)), vmaxq_s8(-b, zero));}
	#endif
#elif SIMD == WASM
	#define addsu8(a, b) (u8x16)wasm_u8x16_add_sat(a, b)
	// absolute differences clamped to 0..128
	#define packabd16(a, b, c, d) (u8x16)abs8(packs16(wasm_i16x8_sub_sat(a, b), wasm_i16x8_sub_sat(c, d)))
#elif SIMD == CLANG
	#define addsu8(a, b) __builtin_elementwise_add_sat((u8x16)(a), (u8x16)(b))
	#define packabd16(a, b, c, d) (u8x16)abs8(packs16(__builtin_elementwise_sub_sat((i16x8)(a), (i16x8)(b)), __builtin_elementwise_sub_sat((i16x8)(c), (i16x8)(d))))
#endif
static always_inline i8x16 expand4(int32_t a) {
	i32x4 x0 = {a};
	i8x16 x1 = ziplo8(x0, x0);
	return ziplo8(x1, x1);
}
static always_inline i8x16 expand2(int64_t a) {
	i64x2 x0 = {a};
	return ziplo8(x0, x0);
}



/**
 * Filter a single edge in place for bS in [0..3].
 * tC0 should equal -1 for each position where bS=0 or beta=0.
 * 
 * I must acknowledge that I looked a LOT at ffmpeg's filters while developing
 * these filters. They taught me many tricks to handle 9~10 bit operations on
 * 8 bit hardware, so I owe them a lot of time saved. Thanks!
 * 
 * For 8-pixel chroma edges we filter both Cb and Cr in lower and upper halves
 * of registers. In these cases note that alpha and beta may contain zero and
 * non-zero values, so we cannot use alpha-1 or beta-1.
 */
#if SIMD == NEON
	#define DEBLOCK_LUMA_SOFT(p2, p1, p0, q0, q1, q2, ialpha, ibeta, itC0) {\
		/* compute all common masks */\
		u8x16 alpha = set8(ialpha);\
		u8x16 beta = set8(ibeta);\
		i8x16 tC0 = expand4(itC0);\
		u8x16 abs0 = vabdq_u8(p0, q0);\
		u8x16 abs1 = vmaxq_u8(vabdq_u8(p1, p0), vabdq_u8(q1, q0));\
		i8x16 filterSamplesFlag = (tC0 >= 0) & (abs0 < alpha) & (abs1 < beta);\
		i8x16 ftC0 = tC0 & filterSamplesFlag;\
		i8x16 apltb = (u8x16)vabdq_u8(p2, p0) < beta;\
		i8x16 aqltb = (u8x16)vabdq_u8(q2, q0) < beta;\
		/* filter p1 and q1 (same as ffmpeg, I couldn't find better) */\
		u8x16 pq0 = vrhaddq_u8(p0, q0);\
		i8x16 pq1 = vhsubq_u8(p1, q1); /* save (p1-q1)>>1 for later */\
		u8x16 lop1 = vqsubq_u8(p1, ftC0);\
		u8x16 hip1 = vqaddq_u8(p1, ftC0);\
		u8x16 loq1 = vqsubq_u8(q1, ftC0);\
		u8x16 hiq1 = vqaddq_u8(q1, ftC0);\
		u8x16 pp1 = vminq_u8(vmaxq_u8(vhaddq_u8(p2, pq0), lop1), hip1);\
		u8x16 qp1 = vminq_u8(vmaxq_u8(vhaddq_u8(q2, pq0), loq1), hiq1);\
		p1 = ifelse_mask(apltb, pp1, p1);\
		q1 = ifelse_mask(aqltb, qp1, q1);\
		/* filter p0 and q0 (by offsetting unsigned to signed to properly saturate q0-p0) */\
		i8x16 tC = (ftC0 - apltb - aqltb) & filterSamplesFlag;\
		i8x16 x0 = vrhaddq_s8(vqsubq_s8(q0 + -128, p0 + -128), pq1 >> 1);\
		i8x16 delta = vmaxq_s8(vminq_s8(x0, tC), -tC);\
		p0 = addsui8(p0, delta);\
		q0 = subsui8(q0, delta);}
	#define DEBLOCK_CHROMA_SOFT(p1, p0, q0, q1, ialpha, ibeta, itC0) {\
		/* compute all common masks */\
		i8x16 shufab = {1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2};\
		i8x16 alpha = shuffle((i32x4){ialpha}, shufab);\
		i8x16 beta = shuffle((i32x4){ibeta}, shufab);\
		i8x16 tC0 = expand2(itC0);\
		u8x16 abs0 = vabdq_u8(p0, q0);\
		u8x16 abs1 = vmaxq_u8(vabdq_u8(p1, p0), vabdq_u8(q1, q0));\
		i8x16 filterSamplesFlag = (tC0 >= 0) & (abs0 < alpha) & (abs1 < beta);\
		/* filter p0 and q0 (by offsetting unsigned to signed to properly saturate q0-p0) */\
		i8x16 c128 = set8(-128);\
		i8x16 pq1 = vhsubq_u8(p1, q1);\
		i8x16 tC = (tC0 - -1) & filterSamplesFlag;\
		i8x16 x0 = vrhaddq_s8(vqsubq_s8(q0 + c128, p0 + c128), pq1 >> 1);\
		i8x16 delta = vmaxq_s8(vminq_s8(x0, tC), -tC);\
		p0 = addsui8(p0, delta);\
		q0 = subsui8(q0, delta);}
#else
	#define DEBLOCK_LUMA_SOFT(p2, p1, p0, q0, q1, q2, ialpha, ibeta, itC0) {\
		/* compute the opposite of filterSamplesFlags as a mask, and transfer the mask bS=0 from tC0 */\
		i8x16 pq0 = subsu8(p0, q0);\
		i8x16 qp0 = subsu8(q0, p0);\
		i8x16 sub0 = subsu8(addsu8(qp0, set8(-128)), pq0); /* save 128+q0-p0 for later */\
		i8x16 abs0 = pq0 | qp0;\
		i8x16 abs1 = subsu8(p1, p0) | subsu8(p0, p1);\
		i8x16 abs2 = subsu8(q1, q0) | subsu8(q0, q1);\
		i8x16 beta = set8(ibeta);\
		i8x16 and = minu8(subsu8(set8(ialpha), abs0), subsu8(beta, maxu8(abs1, abs2)));\
		i8x16 tC0 = expand4(itC0);\
		i8x16 ignoreSamplesFlags = (and == 0) | (tC0 < 0);\
		i8x16 ftC0 = tC0 & ~ignoreSamplesFlags;\
		/* filter p1 and q1 (same as ffmpeg, I couldn't find better) */\
		i8x16 c1 = set8(1);\
		i8x16 x0 = avgu8(p0, q0); /* (p0+q0+1)>>1 */\
		i8x16 x1 = avgu8(p2, x0) - ((p2 ^ x0) & c1); /* (p2+((p0+q0+1)>>1))>>1 */\
		i8x16 x2 = avgu8(q2, x0) - ((q2 ^ x0) & c1); /* (q2+((p0+q0+1)>>1))>>1 */\
		i8x16 pp1 = minu8(maxu8(x1, subsu8(p1, ftC0)), addsu8(p1, ftC0));\
		i8x16 qp1 = minu8(maxu8(x2, subsu8(q1, ftC0)), addsu8(q1, ftC0));\
		i8x16 cm1 = set8(-1);\
		i8x16 bm1 = (i8x16)beta + cm1;\
		i8x16 sub1 = avgu8(p1, q1 ^ cm1); /* save 128+((p1-q1)>>1) for later */\
		i8x16 apltb = subsu8(subsu8(p2, p0), bm1) == subsu8(subsu8(p0, p2), bm1);\
		i8x16 aqltb = subsu8(subsu8(q2, q0), bm1) == subsu8(subsu8(q0, q2), bm1);\
		p1 = ifelse_mask(apltb, pp1, p1);\
		q1 = ifelse_mask(aqltb, qp1, q1);\
		/* filter p0 and q0 (by offsetting signed to unsigned to apply pavg) */\
		i8x16 ftC = (ftC0 - apltb - aqltb) & ~ignoreSamplesFlags;\
		i8x16 x3 = avgu8(sub0, avgu8(sub1, set8(127))); /* 128+((q0-p0+((p1-q1)>>2)+1)>>1) */\
		i8x16 c128 = set8(-128);\
		i8x16 delta = minu8(subsu8(x3, c128), ftC); /* delta if delta>0 */\
		i8x16 ndelta = minu8(subsu8(c128, x3), ftC); /* -delta if delta<0 */\
		p0 = subsu8(addsu8(p0, delta), ndelta);\
		q0 = subsu8(addsu8(q0, ndelta), delta);}
	#define DEBLOCK_CHROMA_SOFT(p1, p0, q0, q1, ialpha, ibeta, itC0) {\
		/* compute the opposite of filterSamplesFlags and apply if to tC */\
		i8x16 c128 = set8(-128);\
		i8x16 pq0 = subsu8(p0, q0);\
		i8x16 qp0 = subsu8(q0, p0);\
		i8x16 sub0 = subsu8(addsu8(qp0, c128), pq0); /* save 128+q0-p0 for later */\
		i8x16 abs0 = pq0 | qp0;\
		i8x16 abs1 = subsu8(p1, p0) | subsu8(p0, p1);\
		i8x16 abs2 = subsu8(q1, q0) | subsu8(q0, q1);\
		i8x16 shufab = {1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2};\
		i8x16 alpha = shuffle((i32x4){ialpha}, shufab);\
		i8x16 beta = shuffle((i32x4){ibeta}, shufab);\
		i8x16 and = minu8(subsu8(alpha, abs0), subsu8(beta, maxu8(abs1, abs2)));\
		i8x16 ignoreSamplesFlags = and == 0;\
		i8x16 cm1 = set8(-1);\
		i8x16 ftC = (expand2(itC0) - cm1) & ~ignoreSamplesFlags;\
		/* filter p0 and q0 (by offsetting signed to unsigned to apply pavg) */\
		i8x16 sub1 = avgu8(p1, q1 ^ cm1); /* 128+((p1-q1)>>1) */\
		i8x16 x3 = avgu8(sub0, avgu8(sub1, set8(127))); /* 128+((q0-p0+((p1-q1)>>2)+1)>>1) */\
		i8x16 delta = minu8(subsu8(x3, c128), ftC); /* delta if delta>0 */\
		i8x16 ndelta = minu8(subsu8(c128, x3), ftC); /* -delta if delta<0 */\
		p0 = subsu8(addsu8(p0, delta), ndelta);\
		q0 = subsu8(addsu8(q0, ndelta), delta);}
#endif



/**
 * Filter a single edge in place for bS=4.
 * 
 * The luma filter uses beta-1 thus should not be used with beta=0.
 */
#if SIMD == NEON
	#define DEBLOCK_LUMA_HARD(p3, p2, p1, p0, q0, q1, q2, q3, ialpha, ibeta) {\
		/* common masks */\
		u8x16 alpha = set8(ialpha);\
		u8x16 beta = set8(ibeta);\
		u8x16 abs0 = vabdq_u8(p0, q0);\
		u8x16 abs1 = vmaxq_u8(vabdq_u8(p1, p0), vabdq_u8(q1, q0));\
		i8x16 filterSamplesFlag = (abs0 < alpha) & (abs1 < beta);\
		i8x16 condpq = abs0 < (alpha >> 2) + 2;\
		i8x16 condp = ((u8x16)vabdq_u8(p2, p0) < beta) & condpq;\
		i8x16 condq = ((u8x16)vabdq_u8(q2, q0) < beta) & condpq;\
		/* common wide sums */\
		u16x8 p10l = vaddl_u8(vget_low_u8(p1), vget_low_u8(p0));\
		u16x8 p10h = cvtaddhi8u16(p1, p0);\
		u16x8 q01l = vaddl_u8(vget_low_u8(q0), vget_low_u8(q1));\
		u16x8 q01h = cvtaddhi8u16(q0, q1);\
		u16x8 p210q0l = p10l + (u16x8)vaddl_u8(vget_low_u8(p2), vget_low_u8(q0));\
		u16x8 p210q0h = p10h + (u16x8)cvtaddhi8u16(p2, q0);\
		u16x8 p0q012l = q01l + (u16x8)vaddl_u8(vget_low_u8(p0), vget_low_u8(q2));\
		u16x8 p0q012h = q01h + (u16x8)cvtaddhi8u16(p0, q2);\
		u16x8 p10q01l = p10l + q01l;\
		u16x8 p10q01h = p10h + q01h;\
		/* compute p'0 and q'0 */\
		u8x16 pp0a = shrrpu16(p210q0l + p10q01l, p210q0h + p10q01h, 3); /* p'0 (first formula) */\
		u8x16 qp0a = shrrpu16(p10q01l + p0q012l, p10q01h + p0q012h, 3); /* q'0 (first formula) */\
		u8x16 pp0b = vrhaddq_u8(p1, vhaddq_u8(p0, q1)); /* p'0 (second formula) */\
		u8x16 qp0b = vrhaddq_u8(q1, vhaddq_u8(q0, p1)); /* q'0 (second formula) */\
		p0 = ifelse_mask(filterSamplesFlag, ifelse_mask(condp, pp0a, pp0b), p0);\
		q0 = ifelse_mask(filterSamplesFlag, ifelse_mask(condq, qp0a, qp0b), q0);\
		/* compute p'1 and q'1 */\
		i8x16 fcondp = condp & filterSamplesFlag;\
		i8x16 fcondq = condq & filterSamplesFlag;\
		p1 = ifelse_mask(fcondp, shrrpu16(p210q0l, p210q0h, 2), p1);\
		q1 = ifelse_mask(fcondq, shrrpu16(p0q012l, p0q012h, 2), q1);\
		/* compute p'2 and q'2 */\
		u16x8 p32l = vaddl_u8(vget_low_u8(p3), vget_low_u8(p2));\
		u16x8 p32h = cvtaddhi8u16(p3, p2);\
		u16x8 q23l = vaddl_u8(vget_low_u8(q2), vget_low_u8(q3));\
		u16x8 q23h = cvtaddhi8u16(q2, q3);\
		p2 = ifelse_mask(fcondp, shrrpu16((p32l << 1) + p210q0l, (p32h << 1) + p210q0h, 3), p2);\
		q2 = ifelse_mask(fcondq, shrrpu16((q23l << 1) + p0q012l, (q23h << 1) + p0q012h, 3), q2);}
	#define DEBLOCK_CHROMA_HARD(p1, p0, q0, q1, ialpha, ibeta) {\
		i8x16 shufab = {1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2};\
		i8x16 alpha = shuffle((i32x4){ialpha}, shufab);\
		i8x16 beta = shuffle((i32x4){ibeta}, shufab);\
		u8x16 abs0 = vabdq_u8(p0, q0);\
		u8x16 abs1 = vmaxq_u8(vabdq_u8(p1, p0), vabdq_u8(q1, q0));\
		i8x16 filterSamplesFlag = (abs0 < alpha) & (abs1 < beta);\
		p0 = ifelse_mask(filterSamplesFlag, vrhaddq_u8(p1, vhaddq_u8(p0, q1)), p0);\
		q0 = ifelse_mask(filterSamplesFlag, vrhaddq_u8(q1, vhaddq_u8(q0, p1)), q0);}
#else
	#define DEBLOCK_LUMA_HARD(p3, p2, p1, p0, q0, q1, q2, q3, ialpha, ibeta) {\
		/* compute the opposite of filterSamplesFlags, and condition masks for filtering modes */\
		i8x16 alpha = set8(ialpha);\
		i8x16 beta = set8(ibeta);\
		i8x16 abs0 = subsu8(p0, q0) | subsu8(q0, p0);\
		i8x16 abs1 = subsu8(p1, p0) | subsu8(p0, p1);\
		i8x16 abs2 = subsu8(q1, q0) | subsu8(q0, q1);\
		i8x16 ignoreSamplesFlags = minu8(subsu8(alpha, abs0), subsu8(beta, maxu8(abs1, abs2))) == 0;\
		i8x16 c1 = set8(1);\
		i8x16 zero = {};\
		i8x16 condpq = subsu8(abs0, avgu8(avgu8(alpha, c1), zero)); /* abs0-((alpha>>2)+1) */\
		i8x16 bm1 = (i8x16)beta - c1;\
		i8x16 condp = (subsu8(subsu8(p2, p0) | subsu8(p0, p2), bm1) | condpq) == zero;\
		i8x16 condq = (subsu8(subsu8(q2, q0) | subsu8(q0, q2), bm1) | condpq) == zero;\
		/* compute p'0 and q'0 */\
		i8x16 fix0 = (p0 ^ q0) & c1;\
		i8x16 pq0 = avgu8(p0, q0) - fix0;\
		i8x16 and0 = fix0 ^ c1;\
		i8x16 p2q1 = avgu8(p2, q1) - ((p2 ^ q1) & c1); /* (p2+q1)/2 */\
		i8x16 q2p1 = avgu8(q2, p1) - ((q2 ^ p1) & c1); /* (q2+p1)/2 */\
		i8x16 p21q1 = avgu8(p2q1, p1) - ((p2q1 ^ p1) & and0); /* p21q1+pq0 == (p2q1+p1+p0+q0)/2 */\
		i8x16 q21p1 = avgu8(q2p1, q1) - ((q2p1 ^ q1) & and0); /* q21p1+pq0 == (q2p1+q1+p0+q0)/2 */\
		i8x16 pp0a = avgu8(p21q1, pq0); /* p'0 (first formula) */\
		i8x16 qp0a = avgu8(q21p1, pq0); /* q'0 (first formula) */\
		i8x16 pp0b = avgu8(p1, avgu8(p0, q1) - ((p0 ^ q1) & c1)); /* p'0 (second formula) */\
		i8x16 qp0b = avgu8(q1, avgu8(q0, p1) - ((q0 ^ p1) & c1)); /* q'0 (second formula) */\
		p0 = ifelse_mask(ignoreSamplesFlags, p0, ifelse_mask(condp, pp0a, pp0b));\
		q0 = ifelse_mask(ignoreSamplesFlags, q0, ifelse_mask(condq, qp0a, qp0b));\
		/* compute p'1 and q'1 */\
		i8x16 fcondp = condp & ~ignoreSamplesFlags;\
		i8x16 fcondq = condq & ~ignoreSamplesFlags;\
		i8x16 p21 = avgu8(p2, p1) - ((p2 ^ p1) & and0); /* p21+pq0 == (p2+p1+p0+q0)/2 */\
		i8x16 q21 = avgu8(q2, q1) - ((q2 ^ q1) & and0); /* q21+pq0 == (q2+q1+q0+p1)/2 */\
		i8x16 pp1 = avgu8(p21, pq0); /* p'1 */\
		i8x16 qp1 = avgu8(q21, pq0); /* q'1 */\
		p1 = ifelse_mask(fcondp, pp1, p1);\
		q1 = ifelse_mask(fcondq, qp1, q1);\
		/* compute p'2 and q'2 */\
		i8x16 fix1 = ((p21 ^ pq0) & c1);\
		i8x16 fix2 = ((q21 ^ pq0) & c1);\
		i8x16 p210q0 = pp1 - fix1; /* (p2+p1+p0+q0)/4 */\
		i8x16 q210p0 = qp1 - fix2; /* (q2+q1+q0+p0)/4 */\
		i8x16 p3p2 = avgu8(p3, p2) - ((p3 ^ p2) & (fix1 ^ c1)); /* p3p2+p210q0 == (p3+p2+(p2+p1+p0+q0)/2)/2 */\
		i8x16 q3q2 = avgu8(q3, q2) - ((q3 ^ q2) & (fix2 ^ c1)); /* q3q2+q210p0 == (q3+q2+(q2+q1+p0+q0)/2)/2 */\
		i8x16 pp2 = avgu8(p3p2, p210q0); /* p'2 */\
		i8x16 qp2 = avgu8(q3q2, q210p0); /* q'2 */\
		p2 = ifelse_mask(fcondp, pp2, p2);\
		q2 = ifelse_mask(fcondq, qp2, q2);}
	#define DEBLOCK_CHROMA_HARD(p1, p0, q0, q1, ialpha, ibeta) {\
		/* compute the opposite of filterSamplesFlags */\
		i8x16 abs0 = subsu8(p0, q0) | subsu8(q0, p0);\
		i8x16 abs1 = subsu8(p1, p0) | subsu8(p0, p1);\
		i8x16 abs2 = subsu8(q1, q0) | subsu8(q0, q1);\
		i8x16 shufab = {1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2};\
		i8x16 alpha = shuffle((i32x4){ialpha}, shufab);\
		i8x16 beta = shuffle((i32x4){ibeta}, shufab);\
		i8x16 and = minu8(subsu8(alpha, abs0), subsu8(beta, maxu8(abs1, abs2)));\
		i8x16 ignoreSamplesFlags = and == 0;\
		/* compute p'0 and q'0 */\
		i8x16 c1 = set8(1);\
		i8x16 pp0b = avgu8(p1, avgu8(p0, q1) - ((p0 ^ q1) & c1)); /* p'0 (second formula) */\
		i8x16 qp0b = avgu8(q1, avgu8(q0, p1) - ((q0 ^ p1) & c1)); /* q'0 (second formula) */\
		p0 = ifelse_mask(ignoreSamplesFlags, p0, pp0b);\
		q0 = ifelse_mask(ignoreSamplesFlags, q0, qp0b);}
#endif



/**
 * Deblock both chroma planes of the current macroblock in place.
 */
static void deblock_CbCr_8bit(Edge264MvcContext *ctx) {
	size_t stride = ctx->t.stride[1] >> 1;
	DECL_SSTRIDE(stride);
	uint8_t * restrict p0 = ctx->samples_mb[1] - 8;
	uint8_t * restrict p7 = p0 + stride * 7;
	uint8_t * restrict pE = p7 + stride * 7;
	i8x16 v0, v1, v2, v3, v4, v5, v6, v7;
	if (mb->filter_edges & 1) {
		// load and transpose both 12x8 matrices (with left macroblock)
		i8x16 xa0 = loadu128(SADDR(p0,  0));
		i8x16 xa8 = loadu128(SADDR(p0,  1));
		i8x16 xa1 = loadu128(SADDR(p0,  2));
		i8x16 xa9 = loadu128(SADDR(p7, -4));
		i8x16 xa2 = loadu128(SADDR(p0,  4));
		i8x16 xaA = loadu128(SADDR(p7, -2));
		i8x16 xa3 = loadu128(SADDR(p7, -1));
		i8x16 xaB = loadu128(SADDR(p7,  0));
		i8x16 xb0 = ziplo8(xa0, xa1);
		i8x16 xb1 = ziphi8(xa0, xa1);
		i8x16 xb2 = ziplo8(xa2, xa3);
		i8x16 xb3 = ziphi8(xa2, xa3);
		i8x16 xb8 = ziplo8(xa8, xa9);
		i8x16 xb9 = ziphi8(xa8, xa9);
		i8x16 xbA = ziplo8(xaA, xaB);
		i8x16 xbB = ziphi8(xaA, xaB);
		i8x16 xc0 = ziphi16(xb0, xb2);
		i8x16 xc1 = ziplo16(xb1, xb3);
		i8x16 xc2 = ziphi16(xb1, xb3);
		i8x16 xc6 = ziphi16(xb8, xbA);
		i8x16 xc7 = ziplo16(xb9, xbB);
		i8x16 xc8 = ziphi16(xb9, xbB);
		i8x16 xa4 = loadu128(SADDR(p7,  1));
		i8x16 xaC = loadu128(SADDR(p7,  2));
		i8x16 xa5 = loadu128(SADDR(pE, -4));
		i8x16 xaD = loadu128(SADDR(p7,  4));
		i8x16 xa6 = loadu128(SADDR(pE, -2));
		i8x16 xaE = loadu128(SADDR(pE, -1));
		i8x16 xa7 = loadu128(SADDR(pE,  0));
		i8x16 xaF = loadu128(SADDR(pE,  1));
		i8x16 xb4 = ziplo8(xa4, xa5);
		i8x16 xb5 = ziphi8(xa4, xa5);
		i8x16 xb6 = ziplo8(xa6, xa7);
		i8x16 xb7 = ziphi8(xa6, xa7);
		i8x16 xc3 = ziphi16(xb4, xb6);
		i8x16 xc4 = ziplo16(xb5, xb7);
		i8x16 xc5 = ziphi16(xb5, xb7);
		i8x16 xbC = ziplo8(xaC, xaD);
		i8x16 xbD = ziphi8(xaC, xaD);
		i8x16 xbE = ziplo8(xaE, xaF);
		i8x16 xbF = ziphi8(xaE, xaF);
		i8x16 xc9 = ziphi16(xbC, xbE);
		i8x16 xcA = ziplo16(xbD, xbF);
		i8x16 xcB = ziphi16(xbD, xbF);
		i8x16 xd0 = ziphi32(xc0, xc3);
		i8x16 xd1 = ziplo32(xc1, xc4);
		i8x16 xd2 = ziphi32(xc1, xc4);
		i8x16 xd3 = ziplo32(xc2, xc5);
		i8x16 xd4 = ziphi32(xc2, xc5);
		i8x16 xd5 = ziphi32(xc6, xc9);
		i8x16 xd6 = ziplo32(xc7, xcA);
		i8x16 xd7 = ziphi32(xc7, xcA);
		i8x16 xd8 = ziplo32(xc8, xcB);
		i8x16 xd9 = ziphi32(xc8, xcB);
		i8x16 vY = ziplo64(xd0, xd5);
		i8x16 vZ = ziphi64(xd0, xd5);
		v0 = ziplo64(xd1, xd6);
		v1 = ziphi64(xd1, xd6);
		v2 = ziplo64(xd2, xd7);
		v3 = ziphi64(xd2, xd7);
		v4 = ziplo64(xd3, xd8);
		v5 = ziphi64(xd3, xd8);
		v6 = ziplo64(xd4, xd9);
		v7 = ziphi64(xd4, xd9);
		p0 += 6;
		p7 += 6;
		pE += 6;
		
		// first vertical edge
		if (mbA->mbIsInterFlag & mb->mbIsInterFlag) {
			int64_t tC0a = ctx->tC0_l[4];
			if (tC0a != -1)
				DEBLOCK_CHROMA_SOFT(vY, vZ, v0, v1, ctx->alpha_s[2], ctx->beta_s[2], tC0a);
		} else {
			DEBLOCK_CHROMA_HARD(vY, vZ, v0, v1, ctx->alpha_s[2], ctx->beta_s[2]);
		}
		
		// store vY/vZ into the left macroblock
		i16x8 xf0 = ziplo8(vY, vZ);
		i16x8 xf1 = ziphi8(vY, vZ);
		*(int16_t *)SADDR(p0,  0) = xf0[0];
		*(int16_t *)SADDR(p0,  1) = xf1[0];
		*(int16_t *)SADDR(p0,  2) = xf0[1];
		*(int16_t *)SADDR(p7, -4) = xf1[1];
		*(int16_t *)SADDR(p0,  4) = xf0[2];
		*(int16_t *)SADDR(p7, -2) = xf1[2];
		*(int16_t *)SADDR(p7, -1) = xf0[3];
		*(int16_t *)SADDR(p7,  0) = xf1[3];
		*(int16_t *)SADDR(p7,  1) = xf0[4];
		*(int16_t *)SADDR(p7,  2) = xf1[4];
		*(int16_t *)SADDR(pE, -4) = xf0[5];
		*(int16_t *)SADDR(p7,  4) = xf1[5];
		*(int16_t *)SADDR(pE, -2) = xf0[6];
		*(int16_t *)SADDR(pE, -1) = xf1[6];
		*(int16_t *)SADDR(pE,  0) = xf0[7];
		*(int16_t *)SADDR(pE,  1) = xf1[7];
		p0 += 2;
		p7 += 2;
		pE += 2;
	} else {
		// load and transpose both 8x8 matrices
		p0 += 8;
		p7 += 8;
		pE += 8;
		i8x16 xa0 = loada64(SADDR(p0,  0));
		i8x16 xa8 = loada64(SADDR(p0,  1));
		i8x16 xa1 = loada64(SADDR(p0,  2));
		i8x16 xa9 = loada64(SADDR(p7, -4));
		i8x16 xa2 = loada64(SADDR(p0,  4));
		i8x16 xaA = loada64(SADDR(p7, -2));
		i8x16 xa3 = loada64(SADDR(p7, -1));
		i8x16 xaB = loada64(SADDR(p7,  0));
		i8x16 xb0 = ziplo8(xa0, xa1);
		i8x16 xb1 = ziplo8(xa2, xa3);
		i8x16 xb4 = ziplo8(xa8, xa9);
		i8x16 xb5 = ziplo8(xaA, xaB);
		i8x16 xc0 = ziplo16(xb0, xb1);
		i8x16 xc1 = ziphi16(xb0, xb1);
		i8x16 xc4 = ziplo16(xb4, xb5);
		i8x16 xc5 = ziphi16(xb4, xb5);
		i8x16 xa4 = loada64(SADDR(p7,  1));
		i8x16 xaC = loada64(SADDR(p7,  2));
		i8x16 xa5 = loada64(SADDR(pE, -4));
		i8x16 xaD = loada64(SADDR(p7,  4));
		i8x16 xa6 = loada64(SADDR(pE, -2));
		i8x16 xaE = loada64(SADDR(pE, -1));
		i8x16 xa7 = loada64(SADDR(pE,  0));
		i8x16 xaF = loada64(SADDR(pE,  1));
		i8x16 xb2 = ziplo8(xa4, xa5);
		i8x16 xb3 = ziplo8(xa6, xa7);
		i8x16 xb6 = ziplo8(xaC, xaD);
		i8x16 xb7 = ziplo8(xaE, xaF);
		i8x16 xc2 = ziplo16(xb2, xb3);
		i8x16 xc3 = ziphi16(xb2, xb3);
		i8x16 xc6 = ziplo16(xb6, xb7);
		i8x16 xc7 = ziphi16(xb6, xb7);
		i8x16 xd0 = ziplo32(xc0, xc2);
		i8x16 xd1 = ziphi32(xc0, xc2);
		i8x16 xd2 = ziplo32(xc1, xc3);
		i8x16 xd3 = ziphi32(xc1, xc3);
		i8x16 xd4 = ziplo32(xc4, xc6);
		i8x16 xd5 = ziphi32(xc4, xc6);
		i8x16 xd6 = ziplo32(xc5, xc7);
		i8x16 xd7 = ziphi32(xc5, xc7);
		v0 = ziplo64(xd0, xd4);
		v1 = ziphi64(xd0, xd4);
		v2 = ziplo64(xd1, xd5);
		v3 = ziphi64(xd1, xd5);
		v4 = ziplo64(xd2, xd6);
		v5 = ziphi64(xd2, xd6);
		v6 = ziplo64(xd3, xd7);
		v7 = ziphi64(xd3, xd7);
	}
	
	// second vertical edge
	int64_t tC0c = ctx->tC0_l[5];
	if (tC0c != -1)
		DEBLOCK_CHROMA_SOFT(v2, v3, v4, v5, ctx->alpha_s[0], ctx->beta_s[0], tC0c);
	
	// transpose both 8x8 matrices
	i8x16 xa0 = ziplo8(v0, v1);
	i8x16 xa1 = ziphi8(v0, v1);
	i8x16 xa2 = ziplo8(v2, v3);
	i8x16 xa3 = ziphi8(v2, v3);
	i8x16 xa4 = ziplo8(v4, v5);
	i8x16 xa5 = ziphi8(v4, v5);
	i8x16 xa6 = ziplo8(v6, v7);
	i8x16 xa7 = ziphi8(v6, v7);
	i8x16 xb0 = ziplo16(xa0, xa2);
	i8x16 xb1 = ziphi16(xa0, xa2);
	i8x16 xb2 = ziplo16(xa1, xa3);
	i8x16 xb3 = ziphi16(xa1, xa3);
	i8x16 xb4 = ziplo16(xa4, xa6);
	i8x16 xb5 = ziphi16(xa4, xa6);
	i8x16 xb6 = ziplo16(xa5, xa7);
	i8x16 xb7 = ziphi16(xa5, xa7);
	i8x16 xc0 = ziplo32(xb0, xb4);
	i8x16 xc1 = ziphi32(xb0, xb4);
	i8x16 xc2 = ziplo32(xb1, xb5);
	i8x16 xc3 = ziphi32(xb1, xb5);
	i8x16 xc4 = ziplo32(xb2, xb6);
	i8x16 xc5 = ziphi32(xb2, xb6);
	i8x16 xc6 = ziplo32(xb3, xb7);
	i8x16 xc7 = ziphi32(xb3, xb7);
	i8x16 h0 = ziplo64(xc0, xc4);
	i8x16 h1 = ziphi64(xc0, xc4);
	i8x16 h2 = ziplo64(xc1, xc5);
	i8x16 h3 = ziphi64(xc1, xc5);
	i8x16 h4 = ziplo64(xc2, xc6);
	i8x16 h5 = ziphi64(xc2, xc6);
	i8x16 h6 = ziplo64(xc3, xc7);
	i8x16 h7 = ziphi64(xc3, xc7);
	
	// first horizontal edge
	if (mb->filter_edges & 2) {
		i8x16 hY = (i64x2){*(int64_t *)(SADDR(p0, -4)), *(int64_t *)(SADDR(p0, -3))};
		i8x16 hZ = (i64x2){*(int64_t *)(SADDR(p0, -2)), *(int64_t *)(SADDR(p0, -1))};
		if (mbB->mbIsInterFlag & mb->mbIsInterFlag) {
			int64_t tC0e = ctx->tC0_l[6];
			if (tC0e != -1)
				DEBLOCK_CHROMA_SOFT(hY, hZ, h0, h1, ctx->alpha_s[3], ctx->beta_s[3], tC0e);
		} else {
			DEBLOCK_CHROMA_HARD(hY, hZ, h0, h1, ctx->alpha_s[3], ctx->beta_s[3]);
		}
		*(int64_t *)SADDR(p0, -2) = ((i64x2)hZ)[0];
		*(int64_t *)SADDR(p0, -1) = ((i64x2)hZ)[1];
	}
	mb->filter_edges = 0; // prevent redundant deblocking with deblock_idc==2 and ASO
	*(int64_t *)SADDR(p0,  0) = ((i64x2)h0)[0];
	*(int64_t *)SADDR(p0,  1) = ((i64x2)h0)[1];
	*(int64_t *)SADDR(p0,  2) = ((i64x2)h1)[0];
	*(int64_t *)SADDR(p7, -4) = ((i64x2)h1)[1];
	
	// second horizontal edge
	int64_t tC0g = ctx->tC0_l[7];
	if (tC0g != -1)
		DEBLOCK_CHROMA_SOFT(h2, h3, h4, h5, ctx->alpha_s[0], ctx->beta_s[0], tC0g);
	*(int64_t *)SADDR(p0,  4) = ((i64x2)h2)[0];
	*(int64_t *)SADDR(p7, -2) = ((i64x2)h2)[1];
	*(int64_t *)SADDR(p7, -1) = ((i64x2)h3)[0];
	*(int64_t *)SADDR(p7,  0) = ((i64x2)h3)[1];
	*(int64_t *)SADDR(p7,  1) = ((i64x2)h4)[0];
	*(int64_t *)SADDR(p7,  2) = ((i64x2)h4)[1];
	*(int64_t *)SADDR(pE, -4) = ((i64x2)h5)[0];
	*(int64_t *)SADDR(p7,  4) = ((i64x2)h5)[1];
	*(int64_t *)SADDR(pE, -2) = ((i64x2)h6)[0];
	*(int64_t *)SADDR(pE, -1) = ((i64x2)h6)[1];
	*(int64_t *)SADDR(pE,  0) = ((i64x2)h7)[0];
	*(int64_t *)SADDR(pE,  1) = ((i64x2)h7)[1];
}



/**
 * Deblock both chroma planes of a 4:2:2 macroblock in place, 8x16 samples each
 * with the rows of Cb and Cr alternating. Its vertical edges take the bS of
 * the luma edges a and c at the same rows, and its horizontal edges at chroma
 * rows 0, 4, 8 and 12 those of the luma edges e, f, g and h (8.7.2), all four
 * filtered whatever the transform size (8.7). Rare enough for plain C, which
 * also deblocks the chroma of field pictures (whose Cb and Cr rows are not
 * those of the vector code, and 4:2:0 then has its edges at chroma rows 0 and 4).
 */
static void deblock_CbCr_scalar(Edge264MvcContext *ctx) {
	int h = ctx->t.mb_height_C;
	const int8_t *tC0v[2] = {(int8_t *)&ctx->tC0_l[4], (int8_t *)&ctx->tC0_l[5]};
	const int8_t *tC0h[4] = {(int8_t *)&ctx->tC0_l[6], (int8_t *)&ctx->tC0_fh_l[0], (int8_t *)&ctx->tC0_l[7], (int8_t *)&ctx->tC0_fh_l[1]};
	if (h == 8) // 4:2:0, edges at the luma edges e and g
		tC0h[1] = tC0h[2];
	for (int iCbCr = 0; iCbCr < 2; iCbCr++) {
		uint8_t *c = ctx->samples_mb[1] + iCbCr * ctx->t.stride_Cr;
		ssize_t row = ctx->t.stride[1];
		for (int dir = 0; dir < 2; dir++) {
			// p1, p0, q0 and q1 are at k = -2..1 steps of across from an edge sample
			ssize_t across = dir ? row : 1;
			ssize_t along = dir ? 1 : row;
			for (int e = 0; e < (dir ? h / 4 : 2); e++) {
				int bS4 = 0, idx = 1 + iCbCr; // alpha and beta of the internal edges
				if (e == 0) {
					if (!(mb->filter_edges & (1 << dir)))
						continue;
					idx = (dir ? 13 : 9) + iCbCr; // those of the edges with B or A
					// the horizontal edges of field pictures take bS 3 (8.7.2.1)
					bS4 = !((dir ? mbB : mbA)->mbIsInterFlag & mb->mbIsInterFlag) && !(dir & ctx->t.field_pic_flag);
				}
				int alpha = ctx->alpha[idx];
				int beta = ctx->beta[idx];
				const int8_t *tC0 = dir ? tC0h[e] : tC0v[e];
				uint8_t *s = c + (dir ? e * 4 * row : e * 4);
				for (int k = 0; k < (dir ? 8 : h); k++, s += along) {
					int t = tC0[iCbCr * 4 + (dir ? k >> 1 : k / (h / 4))]; // one per 4 luma samples along the edge
					if (!bS4 && t < 0)
						continue;
					int p1 = s[-2 * across], p0 = s[-across], q0 = s[0], q1 = s[across];
					if (abs(p0 - q0) >= alpha || abs(p1 - p0) >= beta || abs(q1 - q0) >= beta)
						continue;
					if (bS4) { // (8-480, 8-487) for chromaStyleFilteringFlag
						s[-across] = (2 * p1 + p0 + q1 + 2) >> 2;
						s[0] = (2 * q1 + q0 + p1 + 2) >> 2;
					} else { // (8-467 to 8-470) with tC = tC0 + 1
						int delta = clip3(-t - 1, t + 1, ((q0 - p0) * 4 + p1 - q1 + 4) >> 3);
						s[-across] = clip3(0, 255, p0 + delta);
						s[0] = clip3(0, 255, q0 - delta);
					}
				}
			}
		}
	}
	mb->filter_edges = 0; // prevent redundant deblocking with deblock_idc==2 and ASO
}



/**
 * Deblock the luma plane of the current macroblock in place, then tail call to
 * chroma deblocking.
 */
static void deblock_Y_8bit(Edge264MvcContext *ctx) {
	size_t stride = ctx->t.stride[0];
	DECL_SSTRIDE(stride);
	uint8_t * restrict p0 = ctx->samples_mb[0] - 8;
	uint8_t * restrict p7 = p0 + stride * 7;
	uint8_t * restrict pE = p7 + stride * 7;
	i8x16 v0, v1, v2, v3, v4, v5, v6, v7;
	if (mb->filter_edges & 1) {
		// load and transpose the left 12x16 matrix
		i8x16 xa0 = loadu128(SADDR(p0,  0));
		i8x16 xa1 = loadu128(SADDR(p0,  1));
		i8x16 xa2 = loadu128(SADDR(p0,  2));
		i8x16 xa3 = loadu128(SADDR(p7, -4));
		i8x16 xa4 = loadu128(SADDR(p0,  4));
		i8x16 xa5 = loadu128(SADDR(p7, -2));
		i8x16 xa6 = loadu128(SADDR(p7, -1));
		i8x16 xa7 = loadu128(SADDR(p7,  0));
		i8x16 xb0 = ziplo8(xa0, xa1);
		i8x16 xb1 = ziphi8(xa0, xa1);
		i8x16 xb2 = ziplo8(xa2, xa3);
		i8x16 xb3 = ziphi8(xa2, xa3);
		i8x16 xb4 = ziplo8(xa4, xa5);
		i8x16 xb5 = ziphi8(xa4, xa5);
		i8x16 xb6 = ziplo8(xa6, xa7);
		i8x16 xb7 = ziphi8(xa6, xa7);
		i8x16 xc0 = ziphi16(xb0, xb2);
		i8x16 xc1 = ziplo16(xb1, xb3);
		i8x16 xc2 = ziphi16(xb1, xb3);
		i8x16 xc3 = ziphi16(xb4, xb6);
		i8x16 xc4 = ziplo16(xb5, xb7);
		i8x16 xc5 = ziphi16(xb5, xb7);
		i8x16 xa8 = loadu128(SADDR(p7,  1));
		i8x16 xa9 = loadu128(SADDR(p7,  2));
		i8x16 xaA = loadu128(SADDR(pE, -4));
		i8x16 xaB = loadu128(SADDR(p7,  4));
		i8x16 xaC = loadu128(SADDR(pE, -2));
		i8x16 xaD = loadu128(SADDR(pE, -1));
		i8x16 xaE = loadu128(SADDR(pE,  0));
		i8x16 xaF = loadu128(SADDR(pE,  1));
		i8x16 xb8 = ziplo8(xa8, xa9);
		i8x16 xb9 = ziphi8(xa8, xa9);
		i8x16 xbA = ziplo8(xaA, xaB);
		i8x16 xbB = ziphi8(xaA, xaB);
		i8x16 xbC = ziplo8(xaC, xaD);
		i8x16 xbD = ziphi8(xaC, xaD);
		i8x16 xbE = ziplo8(xaE, xaF);
		i8x16 xbF = ziphi8(xaE, xaF);
		i8x16 xc6 = ziphi16(xb8, xbA);
		i8x16 xc7 = ziplo16(xb9, xbB);
		i8x16 xc8 = ziphi16(xb9, xbB);
		i8x16 xc9 = ziphi16(xbC, xbE);
		i8x16 xcA = ziplo16(xbD, xbF);
		i8x16 xcB = ziphi16(xbD, xbF);
		i8x16 xd0 = ziplo32(xc0, xc3);
		i8x16 xd1 = ziphi32(xc0, xc3);
		i8x16 xd2 = ziplo32(xc1, xc4);
		i8x16 xd3 = ziphi32(xc1, xc4);
		i8x16 xd4 = ziplo32(xc2, xc5);
		i8x16 xd5 = ziphi32(xc2, xc5);
		i8x16 xd6 = ziplo32(xc6, xc9);
		i8x16 xd7 = ziphi32(xc6, xc9);
		i8x16 xd8 = ziplo32(xc7, xcA);
		i8x16 xd9 = ziphi32(xc7, xcA);
		i8x16 xdA = ziplo32(xc8, xcB);
		i8x16 xdB = ziphi32(xc8, xcB);
		i8x16 vW = ziplo64(xd0, xd6);
		i8x16 vX = ziphi64(xd0, xd6);
		i8x16 vY = ziplo64(xd1, xd7);
		i8x16 vZ = ziphi64(xd1, xd7);
		v0 = ziplo64(xd2, xd8);
		v1 = ziphi64(xd2, xd8);
		v2 = ziplo64(xd3, xd9);
		v3 = ziphi64(xd3, xd9);
		v4 = ziplo64(xd4, xdA);
		v5 = ziphi64(xd4, xdA);
		v6 = ziplo64(xd5, xdB);
		v7 = ziphi64(xd5, xdB);
		p0 += 4;
		p7 += 4;
		pE += 4;
		
		// first vertical edge
		if (mbA->mbIsInterFlag & mb->mbIsInterFlag) {
			int tC0a = ctx->tC0_s[0];
			if (tC0a != -1)
				DEBLOCK_LUMA_SOFT(vX, vY, vZ, v0, v1, v2, ctx->alpha[8], ctx->beta[8], tC0a);
		} else if (ctx->alpha[8] != 0) {
			DEBLOCK_LUMA_HARD(vW, vX, vY, vZ, v0, v1, v2, v3, ctx->alpha[8], ctx->beta[8]);
		}
		
		// store vW/vX/vY/vZ into the left macroblock
		i8x16 xe0 = ziplo8(vW, vX);
		i8x16 xe1 = ziphi8(vW, vX);
		i8x16 xe2 = ziplo8(vY, vZ);
		i8x16 xe3 = ziphi8(vY, vZ);
		i32x4 xe4 = ziplo16(xe0, xe2);
		i32x4 xe5 = ziphi16(xe0, xe2);
		i32x4 xe6 = ziplo16(xe1, xe3);
		i32x4 xe7 = ziphi16(xe1, xe3);
		*(int32_t *)SADDR(p0,  0) = xe4[0];
		*(int32_t *)SADDR(p0,  1) = xe4[1];
		*(int32_t *)SADDR(p0,  2) = xe4[2];
		*(int32_t *)SADDR(p7, -4) = xe4[3];
		*(int32_t *)SADDR(p0,  4) = xe5[0];
		*(int32_t *)SADDR(p7, -2) = xe5[1];
		*(int32_t *)SADDR(p7, -1) = xe5[2];
		*(int32_t *)SADDR(p7,  0) = xe5[3];
		*(int32_t *)SADDR(p7,  1) = xe6[0];
		*(int32_t *)SADDR(p7,  2) = xe6[1];
		*(int32_t *)SADDR(pE, -4) = xe6[2];
		*(int32_t *)SADDR(p7,  4) = xe6[3];
		*(int32_t *)SADDR(pE, -2) = xe7[0];
		*(int32_t *)SADDR(pE, -1) = xe7[1];
		*(int32_t *)SADDR(pE,  0) = xe7[2];
		*(int32_t *)SADDR(pE,  1) = xe7[3];
		p0 += 4;
		p7 += 4;
		pE += 4;
	} else {
		// load and transpose the left 8x16 matrix
		p0 += 8;
		p7 += 8;
		pE += 8;
		i8x16 xa0 = loada64(SADDR(p0,  0));
		i8x16 xa1 = loada64(SADDR(p0,  1));
		i8x16 xa2 = loada64(SADDR(p0,  2));
		i8x16 xa3 = loada64(SADDR(p7, -4));
		i8x16 xa4 = loada64(SADDR(p0,  4));
		i8x16 xa5 = loada64(SADDR(p7, -2));
		i8x16 xa6 = loada64(SADDR(p7, -1));
		i8x16 xa7 = loada64(SADDR(p7,  0));
		i8x16 xb0 = ziplo8(xa0, xa1);
		i8x16 xb1 = ziplo8(xa2, xa3);
		i8x16 xb2 = ziplo8(xa4, xa5);
		i8x16 xb3 = ziplo8(xa6, xa7);
		i8x16 xc0 = ziplo16(xb0, xb1);
		i8x16 xc1 = ziphi16(xb0, xb1);
		i8x16 xc2 = ziplo16(xb2, xb3);
		i8x16 xc3 = ziphi16(xb2, xb3);
		i8x16 xa8 = loada64(SADDR(p7,  1));
		i8x16 xa9 = loada64(SADDR(p7,  2));
		i8x16 xaA = loada64(SADDR(pE, -4));
		i8x16 xaB = loada64(SADDR(p7,  4));
		i8x16 xaC = loada64(SADDR(pE, -2));
		i8x16 xaD = loada64(SADDR(pE, -1));
		i8x16 xaE = loada64(SADDR(pE,  0));
		i8x16 xaF = loada64(SADDR(pE,  1));
		i8x16 xb4 = ziplo8(xa8, xa9);
		i8x16 xb5 = ziplo8(xaA, xaB);
		i8x16 xb6 = ziplo8(xaC, xaD);
		i8x16 xb7 = ziplo8(xaE, xaF);
		i8x16 xc4 = ziplo16(xb4, xb5);
		i8x16 xc5 = ziphi16(xb4, xb5);
		i8x16 xc6 = ziplo16(xb6, xb7);
		i8x16 xc7 = ziphi16(xb6, xb7);
		i8x16 xd0 = ziplo32(xc0, xc2);
		i8x16 xd1 = ziphi32(xc0, xc2);
		i8x16 xd2 = ziplo32(xc1, xc3);
		i8x16 xd3 = ziphi32(xc1, xc3);
		i8x16 xd4 = ziplo32(xc4, xc6);
		i8x16 xd5 = ziphi32(xc4, xc6);
		i8x16 xd6 = ziplo32(xc5, xc7);
		i8x16 xd7 = ziphi32(xc5, xc7);
		v0 = ziplo64(xd0, xd4);
		v1 = ziphi64(xd0, xd4);
		v2 = ziplo64(xd1, xd5);
		v3 = ziphi64(xd1, xd5);
		v4 = ziplo64(xd2, xd6);
		v5 = ziphi64(xd2, xd6);
		v6 = ziplo64(xd3, xd7);
		v7 = ziphi64(xd3, xd7);
	}
	
	// second vertical edge
	if (!mb->f.transform_size_8x8_flag) {
		int tC0b = ctx->tC0_s[1];
		if (tC0b != -1)
			DEBLOCK_LUMA_SOFT(v1, v2, v3, v4, v5, v6, ctx->alpha[0], ctx->beta[0], tC0b);
	}
	
	// load and transpose the right 8x16 matrix
	i8x16 xa0 = *(i8x16 *)SADDR(p0,  0);
	i8x16 xa1 = *(i8x16 *)SADDR(p0,  1);
	i8x16 xa2 = *(i8x16 *)SADDR(p0,  2);
	i8x16 xa3 = *(i8x16 *)SADDR(p7, -4);
	i8x16 xa4 = *(i8x16 *)SADDR(p0,  4);
	i8x16 xa5 = *(i8x16 *)SADDR(p7, -2);
	i8x16 xa6 = *(i8x16 *)SADDR(p7, -1);
	i8x16 xa7 = *(i8x16 *)SADDR(p7,  0);
	i8x16 xb0 = ziphi8(xa0, xa1);
	i8x16 xb1 = ziphi8(xa2, xa3);
	i8x16 xb2 = ziphi8(xa4, xa5);
	i8x16 xb3 = ziphi8(xa6, xa7);
	i8x16 xc0 = ziplo16(xb0, xb1);
	i8x16 xc1 = ziphi16(xb0, xb1);
	i8x16 xc2 = ziplo16(xb2, xb3);
	i8x16 xc3 = ziphi16(xb2, xb3);
	i8x16 xa8 = *(i8x16 *)SADDR(p7,  1);
	i8x16 xa9 = *(i8x16 *)SADDR(p7,  2);
	i8x16 xaA = *(i8x16 *)SADDR(pE, -4);
	i8x16 xaB = *(i8x16 *)SADDR(p7,  4);
	i8x16 xaC = *(i8x16 *)SADDR(pE, -2);
	i8x16 xaD = *(i8x16 *)SADDR(pE, -1);
	i8x16 xaE = *(i8x16 *)SADDR(pE,  0);
	i8x16 xaF = *(i8x16 *)SADDR(pE,  1);
	i8x16 xb4 = ziphi8(xa8, xa9);
	i8x16 xb5 = ziphi8(xaA, xaB);
	i8x16 xb6 = ziphi8(xaC, xaD);
	i8x16 xb7 = ziphi8(xaE, xaF);
	i8x16 xc4 = ziplo16(xb4, xb5);
	i8x16 xc5 = ziphi16(xb4, xb5);
	i8x16 xc6 = ziplo16(xb6, xb7);
	i8x16 xc7 = ziphi16(xb6, xb7);
	i8x16 xd0 = ziplo32(xc0, xc2);
	i8x16 xd1 = ziphi32(xc0, xc2);
	i8x16 xd2 = ziplo32(xc1, xc3);
	i8x16 xd3 = ziphi32(xc1, xc3);
	i8x16 xd4 = ziplo32(xc4, xc6);
	i8x16 xd5 = ziphi32(xc4, xc6);
	i8x16 xd6 = ziplo32(xc5, xc7);
	i8x16 xd7 = ziphi32(xc5, xc7);
	i8x16 v8 = ziplo64(xd0, xd4);
	i8x16 v9 = ziphi64(xd0, xd4);
	i8x16 vA = ziplo64(xd1, xd5);
	i8x16 vB = ziphi64(xd1, xd5);
	i8x16 vC = ziplo64(xd2, xd6);
	i8x16 vD = ziphi64(xd2, xd6);
	i8x16 vE = ziplo64(xd3, xd7);
	i8x16 vF = ziphi64(xd3, xd7);
	
	// third vertical edge
	int tC0c = ctx->tC0_s[2];
	if (tC0c != -1)
		DEBLOCK_LUMA_SOFT(v5, v6, v7, v8, v9, vA, ctx->alpha[0], ctx->beta[0], tC0c);
	
	// fourth vertical edge
	if (!mb->f.transform_size_8x8_flag) {
		int tC0d = ctx->tC0_s[3];
		if (tC0d != -1)
			DEBLOCK_LUMA_SOFT(v9, vA, vB, vC, vD, vE, ctx->alpha[0], ctx->beta[0], tC0d);
	}
	
	// transpose the top 16x8 matrix
	i8x16 xe0 = ziplo8(v0, v1);
	i8x16 xe1 = ziplo8(v2, v3);
	i8x16 xe2 = ziplo8(v4, v5);
	i8x16 xe3 = ziplo8(v6, v7);
	i8x16 xe4 = ziplo8(v8, v9);
	i8x16 xe5 = ziplo8(vA, vB);
	i8x16 xe6 = ziplo8(vC, vD);
	i8x16 xe7 = ziplo8(vE, vF);
	i8x16 xf0 = ziplo16(xe0, xe1);
	i8x16 xf1 = ziphi16(xe0, xe1);
	i8x16 xf2 = ziplo16(xe2, xe3);
	i8x16 xf3 = ziphi16(xe2, xe3);
	i8x16 xf4 = ziplo16(xe4, xe5);
	i8x16 xf5 = ziphi16(xe4, xe5);
	i8x16 xf6 = ziplo16(xe6, xe7);
	i8x16 xf7 = ziphi16(xe6, xe7);
	i8x16 xg0 = ziplo32(xf0, xf2);
	i8x16 xg1 = ziphi32(xf0, xf2);
	i8x16 xg2 = ziplo32(xf1, xf3);
	i8x16 xg3 = ziphi32(xf1, xf3);
	i8x16 xg4 = ziplo32(xf4, xf6);
	i8x16 xg5 = ziphi32(xf4, xf6);
	i8x16 xg6 = ziplo32(xf5, xf7);
	i8x16 xg7 = ziphi32(xf5, xf7);
	i8x16 h0 = ziplo64(xg0, xg4);
	i8x16 h1 = ziphi64(xg0, xg4);
	i8x16 h2 = ziplo64(xg1, xg5);
	i8x16 h3 = ziphi64(xg1, xg5);
	i8x16 h4 = ziplo64(xg2, xg6);
	i8x16 h5 = ziphi64(xg2, xg6);
	i8x16 h6 = ziplo64(xg3, xg7);
	i8x16 h7 = ziphi64(xg3, xg7);
	
	// first horizontal edge
	if (mb->filter_edges & 2) {
		i8x16 hx = *(i8x16 *)SADDR(p0, -3);
		i8x16 hy = *(i8x16 *)SADDR(p0, -2);
		i8x16 hz = *(i8x16 *)SADDR(p0, -1);
		if ((mbB->mbIsInterFlag & mb->mbIsInterFlag) || ctx->t.field_pic_flag) { // bS 3 in field pictures (8.7.2.1)
			int tC0e = ctx->tC0_s[4];
			if (tC0e != -1)
				DEBLOCK_LUMA_SOFT(hx, hy, hz, h0, h1, h2, ctx->alpha[12], ctx->beta[12], tC0e);
		} else if (ctx->alpha[12] != 0) {
			i8x16 hw = *(i8x16 *)SADDR(p0, -4);
			DEBLOCK_LUMA_HARD(hw, hx, hy, hz, h0, h1, h2, h3, ctx->alpha[12], ctx->beta[12]);
			*(i8x16 *)SADDR(p0, -3) = hx;
		}
		*(i8x16 *)SADDR(p0, -2) = hy;
		*(i8x16 *)SADDR(p0, -1) = hz;
	}
	*(i8x16 *)SADDR(p0,  0) = h0;
	*(i8x16 *)SADDR(p0,  1) = h1;
	
	// second horizontal edge
	if (!mb->f.transform_size_8x8_flag) {
		int tC0f = ctx->tC0_s[5];
		if (tC0f != -1)
			DEBLOCK_LUMA_SOFT(h1, h2, h3, h4, h5, h6, ctx->alpha[0], ctx->beta[0], tC0f);
	}
	*(i8x16 *)SADDR(p0,  2) = h2;
	*(i8x16 *)SADDR(p7, -4) = h3;
	*(i8x16 *)SADDR(p0,  4) = h4;
	*(i8x16 *)SADDR(p7, -2) = h5;
	
	// transpose the bottom 16x8 matrix
	i8x16 xh0 = ziphi8(v0, v1);
	i8x16 xh1 = ziphi8(v2, v3);
	i8x16 xh2 = ziphi8(v4, v5);
	i8x16 xh3 = ziphi8(v6, v7);
	i8x16 xh4 = ziphi8(v8, v9);
	i8x16 xh5 = ziphi8(vA, vB);
	i8x16 xh6 = ziphi8(vC, vD);
	i8x16 xh7 = ziphi8(vE, vF);
	i8x16 xi0 = ziplo16(xh0, xh1);
	i8x16 xi1 = ziphi16(xh0, xh1);
	i8x16 xi2 = ziplo16(xh2, xh3);
	i8x16 xi3 = ziphi16(xh2, xh3);
	i8x16 xi4 = ziplo16(xh4, xh5);
	i8x16 xi5 = ziphi16(xh4, xh5);
	i8x16 xi6 = ziplo16(xh6, xh7);
	i8x16 xi7 = ziphi16(xh6, xh7);
	i8x16 xj0 = ziplo32(xi0, xi2);
	i8x16 xj1 = ziphi32(xi0, xi2);
	i8x16 xj2 = ziplo32(xi1, xi3);
	i8x16 xj3 = ziphi32(xi1, xi3);
	i8x16 xj4 = ziplo32(xi4, xi6);
	i8x16 xj5 = ziphi32(xi4, xi6);
	i8x16 xj6 = ziplo32(xi5, xi7);
	i8x16 xj7 = ziphi32(xi5, xi7);
	i8x16 h8 = ziplo64(xj0, xj4);
	i8x16 h9 = ziphi64(xj0, xj4);
	i8x16 hA = ziplo64(xj1, xj5);
	i8x16 hB = ziphi64(xj1, xj5);
	i8x16 hC = ziplo64(xj2, xj6);
	i8x16 hD = ziphi64(xj2, xj6);
	i8x16 hE = ziplo64(xj3, xj7);
	i8x16 hF = ziphi64(xj3, xj7);
	
	// third horizontal edge
	int tC0g = ctx->tC0_s[6];
	if (tC0g != -1)
		DEBLOCK_LUMA_SOFT(h5, h6, h7, h8, h9, hA, ctx->alpha[0], ctx->beta[0], tC0g);
	*(i8x16 *)SADDR(p7, -1) = h6;
	*(i8x16 *)SADDR(p7,  0) = h7;
	*(i8x16 *)SADDR(p7,  1) = h8;
	*(i8x16 *)SADDR(p7,  2) = h9;
	
	// fourth horizontal edge
	if (!mb->f.transform_size_8x8_flag) {
		int tC0h = ctx->tC0_s[7];
		if (tC0h != -1)
			DEBLOCK_LUMA_SOFT(h9, hA, hB, hC, hD, hE, ctx->alpha[0], ctx->beta[0], tC0h);
	}
	*(i8x16 *)SADDR(pE, -4) = hA;
	*(i8x16 *)SADDR(p7,  4) = hB;
	*(i8x16 *)SADDR(pE, -2) = hC;
	*(i8x16 *)SADDR(pE, -1) = hD;
	*(i8x16 *)SADDR(pE,  0) = hE;
	*(i8x16 *)SADDR(pE,  1) = hF;
	
	// jump to chroma deblocking filter
	if (ctx->t.ChromaArrayType == 2 || ctx->t.field_pic_flag)
		deblock_CbCr_scalar(ctx);
	else
		deblock_CbCr_8bit(ctx);
}



// Stores of samples around a left edge, which are not aligned.
static always_inline void store16(uint8_t *p, int16_t v) {memcpy(p, &v, 2);}
static always_inline void store32(uint8_t *p, int32_t v) {memcpy(p, &v, 4);}
static always_inline void store64(uint8_t *p, int64_t v) {memcpy(p, &v, 8);}

/**
 * Deblock only the left and top edges of a macroblock, as most of those filtered
 * need no more: a single Inter block without coefficients next to another motion
 * or to coefficients (or any macroblock whose QP is too low for its inner edges).
 * This spares transposing the whole macroblock both ways.
 */
static void deblock_outer_8bit(Edge264MvcContext *ctx) {
	ssize_t sY = ctx->t.stride[0], sC = ctx->t.stride[1], sCr = ctx->t.stride_Cr;
	int chroma = ctx->t.ChromaArrayType != 0; // in monochrome the planes of the frame have a single value
	int edges = mb->filter_edges;
	mb->filter_edges = 0; // prevent redundant deblocking with deblock_idc==2 and ASO
	
	// luma left edge
	uint8_t *p = ctx->samples_mb[0] - 4;
	int interA = mb->mbIsInterFlag & mbA->mbIsInterFlag, tC0a = ctx->tC0_s[0];
	if ((edges & 1) && (interA ? tC0a != -1 : ctx->alpha[8] != 0)) {
		uint8_t *q = p + sY * 8;
		i8x16 xb0 = ziplo8(loadu64(p         ), loadu64(p + sY    ));
		i8x16 xb1 = ziplo8(loadu64(p + sY * 2), loadu64(p + sY * 3));
		i8x16 xb2 = ziplo8(loadu64(p + sY * 4), loadu64(p + sY * 5));
		i8x16 xb3 = ziplo8(loadu64(p + sY * 6), loadu64(p + sY * 7));
		i8x16 xb4 = ziplo8(loadu64(q         ), loadu64(q + sY    ));
		i8x16 xb5 = ziplo8(loadu64(q + sY * 2), loadu64(q + sY * 3));
		i8x16 xb6 = ziplo8(loadu64(q + sY * 4), loadu64(q + sY * 5));
		i8x16 xb7 = ziplo8(loadu64(q + sY * 6), loadu64(q + sY * 7));
		i8x16 xc0 = ziplo16(xb0, xb1);
		i8x16 xc1 = ziphi16(xb0, xb1);
		i8x16 xc2 = ziplo16(xb2, xb3);
		i8x16 xc3 = ziphi16(xb2, xb3);
		i8x16 xc4 = ziplo16(xb4, xb5);
		i8x16 xc5 = ziphi16(xb4, xb5);
		i8x16 xc6 = ziplo16(xb6, xb7);
		i8x16 xc7 = ziphi16(xb6, xb7);
		i8x16 xd0 = ziplo32(xc0, xc2);
		i8x16 xd1 = ziphi32(xc0, xc2);
		i8x16 xd2 = ziplo32(xc1, xc3);
		i8x16 xd3 = ziphi32(xc1, xc3);
		i8x16 xd4 = ziplo32(xc4, xc6);
		i8x16 xd5 = ziphi32(xc4, xc6);
		i8x16 xd6 = ziplo32(xc5, xc7);
		i8x16 xd7 = ziphi32(xc5, xc7);
		i8x16 vW = ziplo64(xd0, xd4);
		i8x16 vX = ziphi64(xd0, xd4);
		i8x16 vY = ziplo64(xd1, xd5);
		i8x16 vZ = ziphi64(xd1, xd5);
		i8x16 v0 = ziplo64(xd2, xd6);
		i8x16 v1 = ziphi64(xd2, xd6);
		i8x16 v2 = ziplo64(xd3, xd7);
		i8x16 v3 = ziphi64(xd3, xd7);
		if (interA) {
			DEBLOCK_LUMA_SOFT(vX, vY, vZ, v0, v1, v2, ctx->alpha[8], ctx->beta[8], tC0a);
			i8x16 xe0 = ziplo8(vY, vZ);
			i8x16 xe1 = ziphi8(vY, vZ);
			i8x16 xe2 = ziplo8(v0, v1);
			i8x16 xe3 = ziphi8(v0, v1);
			i32x4 r[4] = {ziplo16(xe0, xe2), ziphi16(xe0, xe2), ziplo16(xe1, xe3), ziphi16(xe1, xe3)};
			uint8_t *o = p + 2;
			for (int i = 0; i < 4; i++, o += sY * 4) {
				store32(o         , r[i][0]);
				store32(o + sY    , r[i][1]);
				store32(o + sY * 2, r[i][2]);
				store32(o + sY * 3, r[i][3]);
			}
		} else {
			DEBLOCK_LUMA_HARD(vW, vX, vY, vZ, v0, v1, v2, v3, ctx->alpha[8], ctx->beta[8]);
			i8x16 xe0 = ziplo8(vW, vX);
			i8x16 xe1 = ziphi8(vW, vX);
			i8x16 xe2 = ziplo8(vY, vZ);
			i8x16 xe3 = ziphi8(vY, vZ);
			i8x16 xe4 = ziplo8(v0, v1);
			i8x16 xe5 = ziphi8(v0, v1);
			i8x16 xe6 = ziplo8(v2, v3);
			i8x16 xe7 = ziphi8(v2, v3);
			i8x16 xf0 = ziplo16(xe0, xe2);
			i8x16 xf1 = ziphi16(xe0, xe2);
			i8x16 xf2 = ziplo16(xe1, xe3);
			i8x16 xf3 = ziphi16(xe1, xe3);
			i8x16 xf4 = ziplo16(xe4, xe6);
			i8x16 xf5 = ziphi16(xe4, xe6);
			i8x16 xf6 = ziplo16(xe5, xe7);
			i8x16 xf7 = ziphi16(xe5, xe7);
			i64x2 r[8] = {ziplo32(xf0, xf4), ziphi32(xf0, xf4), ziplo32(xf1, xf5), ziphi32(xf1, xf5),
				ziplo32(xf2, xf6), ziphi32(xf2, xf6), ziplo32(xf3, xf7), ziphi32(xf3, xf7)};
			uint8_t *o = p;
			for (int i = 0; i < 8; i++, o += sY * 2) {
				store64(o     , r[i][0]);
				store64(o + sY, r[i][1]);
			}
		}
	}
	
	// chroma left edge, with Cb and Cr in the lower and upper halves of registers
	int64_t tC0Ca = ctx->tC0_l[4];
	if ((edges & 1) && chroma && !(interA && tC0Ca == -1)) {
		static const i8x16 transpose4 = {0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15};
		uint8_t *c = ctx->samples_mb[1] - 2;
		i8x16 xa[4];
		for (int i = 0; i < 4; i++) {
			const uint8_t *s = c + (i >> 1) * sCr + (i & 1) * sC * 4;
			xa[i] = shuffle(loadu32x4(s, s + sC, s + sC * 2, s + sC * 3), transpose4);
		}
		i8x16 xb0 = ziplo32(xa[0], xa[1]);
		i8x16 xb1 = ziphi32(xa[0], xa[1]);
		i8x16 xb2 = ziplo32(xa[2], xa[3]);
		i8x16 xb3 = ziphi32(xa[2], xa[3]);
		i8x16 vY = ziplo64(xb0, xb2);
		i8x16 vZ = ziphi64(xb0, xb2);
		i8x16 v0 = ziplo64(xb1, xb3);
		i8x16 v1 = ziphi64(xb1, xb3);
		if (interA) {
			DEBLOCK_CHROMA_SOFT(vY, vZ, v0, v1, ctx->alpha_s[2], ctx->beta_s[2], tC0Ca);
		} else {
			DEBLOCK_CHROMA_HARD(vY, vZ, v0, v1, ctx->alpha_s[2], ctx->beta_s[2]);
		}
		i16x8 r0 = ziplo8(vZ, v0);
		i16x8 r1 = ziphi8(vZ, v0);
		c++;
		for (int i = 0; i < 8; i++, c += sC) {
			store16(c, r0[i]);
			store16(c + sCr, r1[i]);
		}
	}
	
	// luma top edge
	int interB = mb->mbIsInterFlag & mbB->mbIsInterFlag, tC0e = ctx->tC0_s[4];
	p += 4;
	if ((edges & 2) && (interB ? tC0e != -1 : ctx->alpha[12] != 0)) {
		i8x16 hx = *(i8x16 *)(p - sY * 3);
		i8x16 hy = *(i8x16 *)(p - sY * 2);
		i8x16 hz = *(i8x16 *)(p - sY    );
		i8x16 h0 = *(i8x16 *)(p         );
		i8x16 h1 = *(i8x16 *)(p + sY    );
		i8x16 h2 = *(i8x16 *)(p + sY * 2);
		if (interB) {
			DEBLOCK_LUMA_SOFT(hx, hy, hz, h0, h1, h2, ctx->alpha[12], ctx->beta[12], tC0e);
		} else {
			i8x16 hw = *(i8x16 *)(p - sY * 4);
			i8x16 h3 = *(i8x16 *)(p + sY * 3);
			DEBLOCK_LUMA_HARD(hw, hx, hy, hz, h0, h1, h2, h3, ctx->alpha[12], ctx->beta[12]);
			*(i8x16 *)(p - sY * 3) = hx;
			*(i8x16 *)(p + sY * 2) = h2;
		}
		*(i8x16 *)(p - sY * 2) = hy;
		*(i8x16 *)(p - sY    ) = hz;
		*(i8x16 *)(p         ) = h0;
		*(i8x16 *)(p + sY    ) = h1;
	}
	
	// chroma top edge
	int64_t tC0Ce = ctx->tC0_l[6];
	if ((edges & 2) && chroma && !(interB && tC0Ce == -1)) {
		uint8_t *b = ctx->samples_mb[1], *r = b + sCr;
		i8x16 hY = (i64x2){*(int64_t *)(b - sC * 2), *(int64_t *)(r - sC * 2)};
		i8x16 hZ = (i64x2){*(int64_t *)(b - sC    ), *(int64_t *)(r - sC    )};
		i8x16 h0 = (i64x2){*(int64_t *)(b         ), *(int64_t *)(r         )};
		i8x16 h1 = (i64x2){*(int64_t *)(b + sC    ), *(int64_t *)(r + sC    )};
		if (interB) {
			DEBLOCK_CHROMA_SOFT(hY, hZ, h0, h1, ctx->alpha_s[3], ctx->beta_s[3], tC0Ce);
		} else {
			DEBLOCK_CHROMA_HARD(hY, hZ, h0, h1, ctx->alpha_s[3], ctx->beta_s[3]);
		}
		*(int64_t *)(b - sC) = ((i64x2)hZ)[0];
		*(int64_t *)(r - sC) = ((i64x2)hZ)[1];
		*(int64_t *)(b     ) = ((i64x2)h0)[0];
		*(int64_t *)(r     ) = ((i64x2)h0)[1];
	}
}



/**
 * Compares the motion of an Inter macroblock with that of A and B, when each of
 * the three is a single block, thus both edges have a single value of bS: 0 if
 * the blocks use the same references with vectors that differ by less than an
 * integer sample in frames (half that vertically in fields), either list by
 * list or across lists, and 1 otherwise. Returns bS for A and B in bits 0 and 1.
 */
static always_inline int whole_mb_bS(Edge264MvcContext *ctx, i8x16 c3) {
	int l1 = -(mb->refIdx[4] >= 0), l1A = -(mbA->refIdx[4] >= 0), l1B = -(mbB->refIdx[4] >= 0);
	unsigned refs0 = (uint8_t)mb->refPic[0], refs1 = (uint8_t)(mb->refPic[4] | ~l1);
	unsigned refsA = (uint8_t)mbA->refPic[0] | (uint8_t)(mbA->refPic[4] | ~l1A) << 8;
	unsigned refsB = (uint8_t)mbB->refPic[0] | (uint8_t)(mbB->refPic[4] | ~l1B) << 8;
	unsigned parallel = refs0 | refs1 << 8, cross = refs1 | refs0 << 8;
	int32_t mv0 = mb->mvs_s[0], mv1 = mb->mvs_s[16] & l1;
	i32x4 neighbours = {mbA->mvs_s[0], mbA->mvs_s[16] & l1A, mbB->mvs_s[0], mbB->mvs_s[16] & l1B};
	i32x4 mvs = {mv0, mv1, mv0, mv1}, swapped = {mv1, mv0, mv1, mv0};
	i8x16 diff = subsu8(packabd16(mvs, neighbours, swapped, neighbours), c3);
	unsigned same = movemask((i8x16)((i32x4)diff == 0)); // 4 bits for each of A and B in parallel, then in cross
	int sameA = (refsA == parallel && (same & 0xf)) || (refsA == cross && (same & 0xf00));
	int sameB = (refsB == parallel && (same & 0xf0)) || (refsB == cross && (same & 0xf000));
	return !sameA | !sameB << 1;
}

/**
 * Compute alpha, beta and tC0 for all planes and all edges (labeled a to h in
 * deblocking order) of the current macroblock, then tail-call to luma filter.
 * 
 * One of the hard parts here is computing a mask for bS=1. Edges a/c/e/g and
 * b/d/f/h are handled separately, and we calculate 4 values per edge:
 * _ differences of references in parallel (l0 vs l0, l1 vs l1) -> refs_p
 *   (zero on b/d/f/h edges)
 * _ differences of references in cross (l0 vs l1, l1 vs l0) -> refs_c
 *   (zero on P macroblocks)
 * _ differences of motion vectors in parallel -> mvs_p
 * _ differences of motion vectors in cross -> mvs_c
 *   (zero on P macroblocks)
 * 
 * Then bS is inferred with the help of a Karnaugh map, where the AND operation
 * is achieved using umin8:
 *                 |      refs_p=0       |      refs_p>0       |
 *                 | refs_c=0 | refs_c>0 | refs_c>0 | refs_c=0 |
 * ----------------+----------+----------+----------+----------+
 *         mvs_c=0 |    0     |    0     |    1     |    0     |
 * mvs_p=0 --------+----------+----------+----------+----------+
 *         mvs_c>0 |    0     |    0     |    1     |    1     |
 * ----------------+----------+----------+----------+----------+
 *         mvs_c>0 |    1     |    1     |    1     |    1     |
 * mvs_p>0 --------+----------+----------+----------+----------+
 *         mvs_c=0 |    0     |    1     |    1     |    0     |
 * ----------------+----------+----------+----------+----------+
 */
static noinline void deblock_mb(Edge264MvcContext *ctx)
{
	static const u8x16 idx2alpha[3] =
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 4, 5, 6, 7, 8, 9, 10, 12, 13, 15, 17, 20, 22, 25, 28, 32, 36, 40, 45, 50, 56, 63, 71, 80, 90, 101, 113, 127, 144, 162, 182, 203, 226, 255, 255};
	static const i8x16 idx2beta[3] =
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17, 17, 18, 18};
	static const i8x16 idx2tC0[3][3] = { // modified to disable deblocking when alpha or beta is zero
		{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 6, 6, 7, 8, 9, 10, 11, 13},
		{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 5, 5, 6, 7, 8, 8, 10, 11, 12, 13, 15, 17},
		{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 6, 6, 7, 8, 9, 10, 11, 13, 14, 16, 18, 20, 23, 25},
	};
	if (!mb->filter_edges)
		return;
	
	// compute all values of alpha and beta for each of the color planes first
	mbA = (mb->filter_edges & 1) ? mb - 1 : mb;
	mbB = (mb->filter_edges & 2) ? mb - ctx->deblock_offB : mb;
	i8x16 zero = {};
	
	// most macroblocks and their neighbours are single blocks of similar motion
	// without coefficients, for which no edge is filtered
	uint32_t whole = little_endian32(0x1b5fbbff);
	int whole_bS = -1;
	i8x16 c3 = ctx->t.field_pic_flag ? (i8x16){3, 1, 3, 1, 3, 1, 3, 1, 3, 1, 3, 1, 3, 1, 3, 1} : set8(3);
	if ((mb->mbIsInterFlag & mbA->mbIsInterFlag & mbB->mbIsInterFlag) &&
		mb->f.inter_eqs_s == whole && mbA->f.inter_eqs_s == whole && mbB->f.inter_eqs_s == whole) {
		static const i8x16 rightA = {0, 0, 0, 0, 0, -1, 0, -1, 0, 0, 0, 0, 0, -1, 0, -1};
		static const i8x16 bottomB = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, -1, 0, 0, -1, -1};
		whole_bS = whole_mb_bS(ctx, c3);
		i8x16 nC = mb->nC_Y_v | (mbA->nC_Y_v & rightA) | (mbB->nC_Y_v & bottomB);
		if (whole_bS == 0 && movemask(nC == zero) == 0xffff) {
			mb->filter_edges = 0; // prevent redundant deblocking with deblock_idc==2 and ASO
			return;
		}
	}
	i8x16 qP = set32((int32_t)mb->QP_s & 0xffffff);
	i32x4 qPAB = {(int32_t)mbA->QP_s & 0xffffff, (int32_t)mbB->QP_s & 0xffffff};
	i8x16 qPav = avgu8(qP, ziplo64(qP, qPAB)); // mid/mid/A/B
	i8x16 c51 = set8(51);
	// the offsets of the slice containing the macroblock (8.7.2.2), and the
	// QpBdOffset of QP' (equal for luma and chroma) since qPp is QP (8-461)
	int FilterOffsetA = ((int8_t)(mb->QP[3] << 4) >> 4) * 2 - ctx->t.QpBdOffset_Y;
	int FilterOffsetB = ((int8_t)mb->QP[3] >> 4) * 2 - ctx->t.QpBdOffset_Y;
	// ARM64 can use vsqaddq_u8 here but this is not critical
	i8x16 indexA = minu8(max8(qPav + set8(FilterOffsetA), zero), c51);
	i8x16 indexB = minu8(max8(qPav + set8(FilterOffsetB), zero), c51);
	i8x16 c4 = set8(4);
	i8x16 Am4 = subsu8(indexA, c4);
	ctx->alpha_v = shuffle3((const i8x16 *)idx2alpha, Am4);
	ctx->beta_v = shuffle3(idx2beta, subsu8(indexB, c4));
	
	// initialize tC0 for bS=1/2/3
	if (!mb->mbIsInterFlag) {
		i8x16 tC03 = shuffle3(idx2tC0[2], Am4);
		ctx->tC0_v[0] = ctx->tC0_v[1] = broadcast8(tC03, 0);
		ctx->tC0_v[2] = ctx->tC0_v[3] = shuffle(tC03, ((i8x16){-1, -1, -1, -1, -1, -1, -1, -1, 1, 1, 1, 1, 2, 2, 2, 2}));
		if (ctx->t.ChromaArrayType == 2) // the chroma edges at f and h, internal like g
			ctx->tC0_fh_v = shuffle(tC03, ((i8x16){1, 1, 1, 1, 2, 2, 2, 2, 1, 1, 1, 1, 2, 2, 2, 2}));
	} else {
		i8x16 tC01 = shuffle3(idx2tC0[0], Am4);
		i8x16 tC02 = shuffle3(idx2tC0[1], Am4);
		
		// compute masks for bS!=1 based on equality of references and motion vectors,
		// whose vertical components differ by 4 quarter frame samples in frames, by
		// 2 quarter field samples in fields (8.7.2.1)
		i8x16 bS0aceg, bS0bdfh;
		static const i8x16 shufVHAB = {0, 2, 1, 3, 0, 1, 2, 3, 9, 11, 0, 2, 14, 15, 0, 1};
		if (whole_bS >= 0) {
			bS0aceg = (i32x4){(whole_bS & 1) - 1, -1, (whole_bS >> 1) - 1, -1};
			bS0bdfh = set8(-1);
		} else if ((mb->refIdx_s[1] & mbA->refIdx_s[1] & mbB->refIdx_s[1]) == -1) { // P macroblocks
			i16x8 mvsv0 = unziphi32(mbA->mvs_v[1], mbA->mvs_v[3]);
			i16x8 mvsv1 = unziplo32(mb->mvs_v[0], mb->mvs_v[2]);
			i16x8 mvsv2 = unziphi32(mb->mvs_v[0], mb->mvs_v[2]);
			i16x8 mvsv3 = unziplo32(mb->mvs_v[1], mb->mvs_v[3]);
			i16x8 mvsv4 = unziphi32(mb->mvs_v[1], mb->mvs_v[3]);
			i16x8 mvsh0 = ziphi64(mbB->mvs_v[2], mbB->mvs_v[3]);
			i16x8 mvsh1 = ziplo64(mb->mvs_v[0], mb->mvs_v[1]);
			i16x8 mvsh2 = ziphi64(mb->mvs_v[0], mb->mvs_v[1]);
			i16x8 mvsh3 = ziplo64(mb->mvs_v[2], mb->mvs_v[3]);
			i16x8 mvsh4 = ziphi64(mb->mvs_v[2], mb->mvs_v[3]);
			i8x16 mvsac = packabd16(mvsv0, mvsv1, mvsv2, mvsv3);
			i8x16 mvsbd = packabd16(mvsv1, mvsv2, mvsv3, mvsv4);
			i8x16 mvseg = packabd16(mvsh0, mvsh1, mvsh2, mvsh3);
			i8x16 mvsfh = packabd16(mvsh1, mvsh2, mvsh3, mvsh4);
			i8x16 mvsaceg = packs16(subsu8(mvsac, c3), subsu8(mvseg, c3));
			i8x16 mvsbdfh = packs16(subsu8(mvsbd, c3), subsu8(mvsfh, c3));
			i8x16 refs = shuffle(((i32x4){mb->refPic_s[0], 0, mbA->refPic_s[0], mbB->refPic_s[0]}), shufVHAB); // (v0,h0,A0,B0)
			i8x16 neq = refs ^ shr128(refs, 8); // (v0^A0,h0^B0,0,0)
			i8x16 refsaceg = ziplo8(neq, neq);
			bS0aceg = (refsaceg | mvsaceg) == zero;
			bS0bdfh = mvsbdfh == zero;
		} else {
			// P macroblocks of pictures mixing P and B slices leave their L1 motion
			// vectors unwritten, so they are zeroed here when no L1 refIdx is set.
			i16x8 l1 = set32(-(mb->refIdx_s[1] != -1));
			i16x8 l1A = set32(-(mbA->refIdx_s[1] != -1));
			i16x8 l1B = set32(-(mbB->refIdx_s[1] != -1));
			if (mb->f.inter_eqs_s == little_endian32(0x1b5fbbff)) { // 16x16 B macroblock
				i16x8 mvsv0l0 = unziphi32(mbA->mvs_v[1], mbA->mvs_v[3]);
				i16x8 mvsv1l0 = unziplo32(mb->mvs_v[0], mb->mvs_v[2]);
				i16x8 mvsv0l1 = unziphi32((mbA->mvs_v[5] & l1A), (mbA->mvs_v[7] & l1A));
				i16x8 mvsv1l1 = unziplo32((mb->mvs_v[4] & l1), (mb->mvs_v[6] & l1));
				i16x8 mvsh0l0 = ziphi64(mbB->mvs_v[2], mbB->mvs_v[3]);
				i16x8 mvsh1l0 = ziplo64(mb->mvs_v[0], mb->mvs_v[1]);
				i16x8 mvsh0l1 = ziphi64((mbB->mvs_v[6] & l1B), (mbB->mvs_v[7] & l1B));
				i16x8 mvsh1l1 = ziplo64((mb->mvs_v[4] & l1), (mb->mvs_v[5] & l1));
				i8x16 mvsael00 = packabd16(mvsv0l0, mvsv1l0, mvsh0l0, mvsh1l0);
				i8x16 mvsael01 = packabd16(mvsv0l0, mvsv1l1, mvsh0l0, mvsh1l1);
				i8x16 mvsael10 = packabd16(mvsv0l1, mvsv1l0, mvsh0l1, mvsh1l0);
				i8x16 mvsael11 = packabd16(mvsv0l1, mvsv1l1, mvsh0l1, mvsh1l1);
				i8x16 mvsaep = subsu8(maxu8(mvsael00, mvsael11), c3);
				i8x16 mvsaec = subsu8(maxu8(mvsael01, mvsael10), c3);
				i8x16 mvsacegp = ziplo32(packs16(mvsaep, zero), zero);
				i8x16 mvsacegc = ziplo32(packs16(mvsaec, zero), zero);
				i64x2 refPic = {mb->refPic_l};
				i64x2 refPicAB = {mbA->refPic_l, mbB->refPic_l};
				i8x16 refs0 = shuffle(unziplo32(refPic, refPicAB), shufVHAB); // (v0,h0,A0,B0)
				i8x16 refs1 = shuffle(unziphi32(refPic, refPicAB), shufVHAB); // (v1,h1,A1,B1)
				i8x16 neq0 = refs0 ^ (i8x16)shrd128(refs1, refs0, 8); // (v0^A1,h0^B1,A0^v0,B0^h0)
				i8x16 neq1 = refs1 ^ (i8x16)shrd128(refs0, refs1, 8); // (v1^A0,h1^B0,A1^v1,B1^h1)
				i8x16 refsaceg = neq0 | neq1; // low=cross, high=parallel
				i8x16 refsacegc = ziplo8(refsaceg, refsaceg);
				i8x16 refsacegp = ziphi8(refsaceg, refsaceg);
				i8x16 neq3 = minu8(refsacegp, refsacegc) | minu8(mvsacegp, mvsacegc);
				i8x16 neq4 = minu8(refsacegp, mvsacegc) | minu8(mvsacegp, refsacegc);
				bS0aceg = (neq3 | neq4) == zero;
				bS0bdfh = set8(-1);
			} else { // B macroblocks
				i16x8 mvsv0l0 = unziphi32(mbA->mvs_v[1], mbA->mvs_v[3]);
				i16x8 mvsv1l0 = unziplo32(mb->mvs_v[0], mb->mvs_v[2]);
				i16x8 mvsv2l0 = unziphi32(mb->mvs_v[0], mb->mvs_v[2]);
				i16x8 mvsv3l0 = unziplo32(mb->mvs_v[1], mb->mvs_v[3]);
				i16x8 mvsv4l0 = unziphi32(mb->mvs_v[1], mb->mvs_v[3]);
				i16x8 mvsv0l1 = unziphi32((mbA->mvs_v[5] & l1A), (mbA->mvs_v[7] & l1A));
				i16x8 mvsv1l1 = unziplo32((mb->mvs_v[4] & l1), (mb->mvs_v[6] & l1));
				i16x8 mvsv2l1 = unziphi32((mb->mvs_v[4] & l1), (mb->mvs_v[6] & l1));
				i16x8 mvsv3l1 = unziplo32((mb->mvs_v[5] & l1), (mb->mvs_v[7] & l1));
				i16x8 mvsv4l1 = unziphi32((mb->mvs_v[5] & l1), (mb->mvs_v[7] & l1));
				i8x16 mvsacl00 = packabd16(mvsv0l0, mvsv1l0, mvsv2l0, mvsv3l0);
				i8x16 mvsbdl00 = packabd16(mvsv1l0, mvsv2l0, mvsv3l0, mvsv4l0);
				i8x16 mvsacl01 = packabd16(mvsv0l0, mvsv1l1, mvsv2l0, mvsv3l1);
				i8x16 mvsbdl01 = packabd16(mvsv1l0, mvsv2l1, mvsv3l0, mvsv4l1);
				i8x16 mvsacl10 = packabd16(mvsv0l1, mvsv1l0, mvsv2l1, mvsv3l0);
				i8x16 mvsbdl10 = packabd16(mvsv1l1, mvsv2l0, mvsv3l1, mvsv4l0);
				i8x16 mvsacl11 = packabd16(mvsv0l1, mvsv1l1, mvsv2l1, mvsv3l1);
				i8x16 mvsbdl11 = packabd16(mvsv1l1, mvsv2l1, mvsv3l1, mvsv4l1);
				i8x16 mvsacp = subsu8(maxu8(mvsacl00, mvsacl11), c3);
				i8x16 mvsbdp = subsu8(maxu8(mvsbdl00, mvsbdl11), c3);
				i8x16 mvsacc = subsu8(maxu8(mvsacl01, mvsacl10), c3);
				i8x16 mvsbdc = subsu8(maxu8(mvsbdl01, mvsbdl10), c3);
				i16x8 mvsh0l0 = ziphi64(mbB->mvs_v[2], mbB->mvs_v[3]);
				i16x8 mvsh1l0 = ziplo64(mb->mvs_v[0], mb->mvs_v[1]);
				i16x8 mvsh2l0 = ziphi64(mb->mvs_v[0], mb->mvs_v[1]);
				i16x8 mvsh3l0 = ziplo64(mb->mvs_v[2], mb->mvs_v[3]);
				i16x8 mvsh4l0 = ziphi64(mb->mvs_v[2], mb->mvs_v[3]);
				i16x8 mvsh0l1 = ziphi64((mbB->mvs_v[6] & l1B), (mbB->mvs_v[7] & l1B));
				i16x8 mvsh1l1 = ziplo64((mb->mvs_v[4] & l1), (mb->mvs_v[5] & l1));
				i16x8 mvsh2l1 = ziphi64((mb->mvs_v[4] & l1), (mb->mvs_v[5] & l1));
				i16x8 mvsh3l1 = ziplo64((mb->mvs_v[6] & l1), (mb->mvs_v[7] & l1));
				i16x8 mvsh4l1 = ziphi64((mb->mvs_v[6] & l1), (mb->mvs_v[7] & l1));
				i8x16 mvsegl00 = packabd16(mvsh0l0, mvsh1l0, mvsh2l0, mvsh3l0);
				i8x16 mvsfhl00 = packabd16(mvsh1l0, mvsh2l0, mvsh3l0, mvsh4l0);
				i8x16 mvsegl01 = packabd16(mvsh0l0, mvsh1l1, mvsh2l0, mvsh3l1);
				i8x16 mvsfhl01 = packabd16(mvsh1l0, mvsh2l1, mvsh3l0, mvsh4l1);
				i8x16 mvsegl10 = packabd16(mvsh0l1, mvsh1l0, mvsh2l1, mvsh3l0);
				i8x16 mvsfhl10 = packabd16(mvsh1l1, mvsh2l0, mvsh3l1, mvsh4l0);
				i8x16 mvsegl11 = packabd16(mvsh0l1, mvsh1l1, mvsh2l1, mvsh3l1);
				i8x16 mvsfhl11 = packabd16(mvsh1l1, mvsh2l1, mvsh3l1, mvsh4l1);
				i8x16 mvsegp = subsu8(maxu8(mvsegl00, mvsegl11), c3);
				i8x16 mvsfhp = subsu8(maxu8(mvsfhl00, mvsfhl11), c3);
				i8x16 mvsegc = subsu8(maxu8(mvsegl01, mvsegl10), c3);
				i8x16 mvsfhc = subsu8(maxu8(mvsfhl01, mvsfhl10), c3);
				i8x16 mvsacegp = packs16(mvsacp, mvsegp);
				i8x16 mvsbdfhp = packs16(mvsbdp, mvsfhp);
				i8x16 mvsacegc = packs16(mvsacc, mvsegc);
				i8x16 mvsbdfhc = packs16(mvsbdc, mvsfhc);
				i64x2 refPic = {mb->refPic_l};
				i64x2 refPicAB = {mbA->refPic_l, mbB->refPic_l};
				i8x16 refs0 = shuffle(unziplo32(refPic, refPicAB), shufVHAB); // (v0,h0,A0,B0)
				i8x16 refs1 = shuffle(unziphi32(refPic, refPicAB), shufVHAB); // (v1,h1,A1,B1)
				i8x16 neq0 = refs0 ^ shrd128(refs1, refs0, 8); // (v0^A1,h0^B1,A0^v0,B0^h0)
				i8x16 neq1 = refs1 ^ shrd128(refs0, refs1, 8); // (v1^A0,h1^B0,A1^v1,B1^h1)
				i8x16 neq2 = refs0 ^ refs1;
				i8x16 refsaceg = neq0 | neq1; // low=cross, high=parallel
				i8x16 refsacegc = ziplo8(refsaceg, refsaceg);
				i8x16 refsacegp = ziphi8(refsaceg, refsaceg);
				i8x16 refsbdfhc = ziplo8(neq2, neq2);
				i8x16 neq3 = minu8(refsacegp, refsacegc) | minu8(mvsacegp, mvsacegc);
				i8x16 neq4 = minu8(refsacegp, mvsacegc) | minu8(mvsacegp, refsacegc);
				bS0aceg = (neq3 | neq4) == zero;
				bS0bdfh = minu8(mvsbdfhp, refsbdfhc | mvsbdfhc) == zero;
			}
		}
		i8x16 bS0abcd = ziplo32(bS0aceg, bS0bdfh);
		i8x16 bS0efgh = ziphi32(bS0aceg, bS0bdfh);
		i8x16 bS0aacc = ziplo32(bS0aceg, bS0aceg);
		i8x16 bS0eegg = ziphi32(bS0aceg, bS0aceg);
		
		// (for 8x8 blocks with CAVLC, nC_Y_v tells which 8x8 blocks have
		// coefficients, see parse_slice_data)
		i8x16 nC = mb->nC_Y_v;
		
		// compute masks for edges with bS=2
		static const i8x16 shufV = {0, 2, 8, 10, 1, 3, 9, 11, 4, 6, 12, 14, 5, 7, 13, 15};
		static const i8x16 shufH = {0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15};
		i8x16 nnzv = shuffle(nC, shufV);
		i8x16 nnzl = shuffle(mbA->nC_Y_v, shufV);
		i8x16 nnzh = shuffle(nC, shufH);
		i8x16 nnzt = shuffle(mbB->nC_Y_v, shufH);
		i8x16 bS2abcd = (nnzv | shrd128(nnzl, nnzv, 12)) > zero;
		i8x16 bS2efgh = (nnzh | shrd128(nnzt, nnzh, 12)) > zero;
		i8x16 bS2aacc = trnlo32(bS2abcd, bS2abcd);
		i8x16 bS2eegg = trnlo32(bS2efgh, bS2efgh);
		
		// shuffle, blend and store tC0 values (tC00 is -1)
		static const i8x16 shuf0 = {8, 8, 8, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
		static const i8x16 shuf1 = {12, 12, 12, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
		static const i8x16 shuf2 = {9, 9, 9, 9, 10, 10, 10, 10, 1, 1, 1, 1, 2, 2, 2, 2};
		static const i8x16 shuf3 = {13, 13, 13, 13, 14, 14, 14, 14, 1, 1, 1, 1, 2, 2, 2, 2};
		ctx->tC0_v[0] = ifelse_mask(bS2abcd, shuffle(tC02, shuf0), bS0abcd | shuffle(tC01, shuf0));
		ctx->tC0_v[1] = ifelse_mask(bS2efgh, shuffle(tC02, shuf1), bS0efgh | shuffle(tC01, shuf1));
		ctx->tC0_v[2] = ifelse_mask(bS2aacc, shuffle(tC02, shuf2), bS0aacc | shuffle(tC01, shuf2));
		ctx->tC0_v[3] = ifelse_mask(bS2eegg, shuffle(tC02, shuf3), bS0eegg | shuffle(tC01, shuf3));
		i8x16 tC0 = ctx->tC0_v[0] & ctx->tC0_v[1] & ctx->tC0_v[2] & ctx->tC0_v[3];
		if (ctx->t.ChromaArrayType == 2) { // the chroma edges at f and h, internal like g
			static const i8x16 shufI = {1, 1, 1, 1, 2, 2, 2, 2, 1, 1, 1, 1, 2, 2, 2, 2};
			i8x16 bS2ffhh = trnhi32(bS2efgh, bS2efgh);
			i8x16 bS0ffhh = ziphi32(bS0bdfh, bS0bdfh);
			ctx->tC0_fh_v = ifelse_mask(bS2ffhh, shuffle(tC02, shufI), bS0ffhh | shuffle(tC01, shufI));
			tC0 &= ctx->tC0_fh_v;
		}
		
		// skip the loads, transposes and stores when no edge is filtered at all,
		// as between motion-compensated macroblocks without residuals
		if ((mbA->mbIsInterFlag & mbB->mbIsInterFlag) && movemask(tC0 == set8(-1)) == 0xffff) {
			mb->filter_edges = 0; // prevent redundant deblocking with deblock_idc==2 and ASO
			return;
		}
	}
	
	// (the edges at b, d, f and h are only those of 4x4 blocks)
	int32_t inner = ctx->tC0_s[2] & ctx->tC0_s[6] & ctx->tC0_s[10] & ctx->tC0_s[11] & ctx->tC0_s[14] & ctx->tC0_s[15] &
		(ctx->tC0_s[1] & ctx->tC0_s[3] & ctx->tC0_s[5] & ctx->tC0_s[7] | -(int32_t)mb->f.transform_size_8x8_flag);
	if (inner == -1 && ctx->t.ChromaArrayType < 2 && !ctx->t.px_shift && !ctx->t.field_pic_flag) {
		deblock_outer_8bit(ctx);
		return;
	}
	
	// The horizontal edge of a macroblock of a field picture next to an intra
	// macroblock takes bS 3 rather than 4 (8.7.2.1), with the tC0 of its own
	// qPav (the lanes of B in idx2tC0).
	if (ctx->t.field_pic_flag && (mb->filter_edges & 2) && !(mbB->mbIsInterFlag & mb->mbIsInterFlag)) {
		i8x16 tC03 = shuffle3(idx2tC0[2], Am4);
		ctx->tC0_s[4] = (int32_t)((uint8_t)tC03[12] * 0x01010101u);
		ctx->tC0_s[12] = (int32_t)((uint8_t)tC03[13] * 0x01010101u);
		ctx->tC0_s[13] = (int32_t)((uint8_t)tC03[14] * 0x01010101u);
	}
	
	// jump to luma deblocking filter
	if (ctx->t.px_shift)
		hbd_deblock_mb(ctx);
	else
		deblock_Y_8bit(ctx);
}



/**
 * Deblocking of MBAFF frames (8.7), once all their macroblocks are decoded.
 * The edges between macroblock pairs of different kinds (mixedModeEdgeFlag)
 * filter samples of other rows than the edges of a picture of a single kind,
 * with a bS and thresholds that may change on every row, so this is done
 * sample row by sample row, finding the macroblocks of the samples p0 and q0
 * in the frame (6.4.1).
 */
typedef struct {
	const Edge264MvcMacroblock *m;
	int8_t blk; // luma4x4BlkIdx of the sample
	int8_t field;
	int16_t pair; // pair address, telling the pairs apart
} MbaffSample;

static always_inline MbaffSample mbaff_sample(Edge264MvcContext *ctx, int x, int y) {
	int w = ctx->t.pic_width_in_mbs;
	const Edge264MvcMacroblock *top = ctx->t.mb_buffer + (x >> 4) + (y >> 5) * 2 * (w + 1);
	int field = top->f.mb_field_decoding_flag;
	int bot = field ? y & 1 : (y >> 4) & 1;
	int row = field ? (y & 31) >> 1 : y & 15, col = x & 15;
	MbaffSample s = {top + bot * (w + 1), (row >> 3) * 8 + (col >> 3) * 4 + ((row & 7) >> 2) * 2 + ((col & 7) >> 2), field, (x >> 4) + (y >> 5) * w};
	return s;
}

// 8.7.2.1, from the luma samples p0 and q0
static int mbaff_bS(MbaffSample p, MbaffSample q, int vertical) {
	int mixed = p.pair != q.pair && p.field != q.field;
	int intra = !p.m->mbIsInterFlag || !q.m->mbIsInterFlag;
	if (intra) {
		if (p.m != q.m && ((!p.field && !q.field) || vertical))
			return 4;
		if (!mixed || !vertical)
			return 3;
	}
	if (p.m->nC_Y[p.blk] || q.m->nC_Y[q.blk])
		return 2;
	if (mixed)
		return 1;
	int lim = p.field ? 2 : 4; // vertical difference of 4 quarter frame samples (NOTE 3)
	int i8p = p.blk >> 2, i8q = q.blk >> 2;
	int rp0 = p.m->refIdx[i8p] >= 0 ? p.m->refPic[i8p] : -1, rp1 = p.m->refIdx[4 + i8p] >= 0 ? p.m->refPic[4 + i8p] : -1;
	int rq0 = q.m->refIdx[i8q] >= 0 ? q.m->refPic[i8q] : -1, rq1 = q.m->refIdx[4 + i8q] >= 0 ? q.m->refPic[4 + i8q] : -1;
	const int16_t *mp0 = p.m->mvs + p.blk * 2, *mp1 = p.m->mvs + 32 + p.blk * 2;
	const int16_t *mq0 = q.m->mvs + q.blk * 2, *mq1 = q.m->mvs + 32 + q.blk * 2;
	#define MV_FAR(a, b) (abs((a)[0] - (b)[0]) >= 4 || abs((a)[1] - (b)[1]) >= lim)
	int np = (rp0 >= 0) + (rp1 >= 0), nq = (rq0 >= 0) + (rq1 >= 0);
	if (np != nq)
		return 1;
	if (np == 1) {
		int refp = rp0 >= 0 ? rp0 : rp1, refq = rq0 >= 0 ? rq0 : rq1;
		const int16_t *mvp = rp0 >= 0 ? mp0 : mp1, *mvq = rq0 >= 0 ? mq0 : mq1;
		return refp != refq || MV_FAR(mvp, mvq);
	}
	if (np == 0)
		return 0;
	if (!((rp0 == rq0 && rp1 == rq1) || (rp0 == rq1 && rp1 == rq0)))
		return 1;
	if (rp0 != rp1) {
		if (rp0 == rq0)
			return MV_FAR(mp0, mq0) || MV_FAR(mp1, mq1);
		return MV_FAR(mp0, mq1) || MV_FAR(mp1, mq0);
	}
	return (MV_FAR(mp0, mq0) || MV_FAR(mp1, mq1)) && (MV_FAR(mp0, mq1) || MV_FAR(mp1, mq0));
	#undef MV_FAR
}

// 8.7.2.2 to 8.7.2.4 on one set of samples, at stride step from p0 to q0
static void mbaff_filter(Edge264MvcContext *ctx, uint8_t *q0p, ssize_t step, int bS, int chroma, int iCbCr,
	const Edge264MvcMacroblock *mp, const Edge264MvcMacroblock *mq)
{
	static const uint8_t alpha_t[52] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 4, 5, 6, 7, 8, 9, 10, 12, 13,
		15, 17, 20, 22, 25, 28, 32, 36, 40, 45, 50, 56, 63, 71, 80, 90, 101, 113, 127, 144, 162, 182, 203, 226, 255, 255};
	static const uint8_t beta_t[52] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4,
		6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17, 17, 18, 18};
	static const uint8_t tC0_t[3][52] = {
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 6, 6, 7, 8, 9, 10, 11, 13},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 5, 5, 6, 7, 8, 8, 10, 11, 12, 13, 15, 17},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 6, 6, 7, 8, 9, 10, 11, 13, 14, 16, 18, 20, 23, 25},
	};
	if (bS == 0)
		return;
	int c = chroma ? 1 + iCbCr : 0;
	int QpBdOffset = chroma ? ctx->t.QpBdOffset_C : ctx->t.QpBdOffset_Y;
	int qPav = (mp->QP[c] - QpBdOffset + mq->QP[c] - QpBdOffset + 1) >> 1;
	int FilterOffsetA = ((int8_t)(mq->QP[3] << 4) >> 4) * 2;
	int FilterOffsetB = ((int8_t)mq->QP[3] >> 4) * 2;
	int indexA = clip3(0, 51, qPav + FilterOffsetA);
	int indexB = clip3(0, 51, qPav + FilterOffsetB);
	int shift = ctx->t.px_shift ? __builtin_ctz(ctx->t.samples_clip[c][0] + 1) - 8 : 0;
	int alpha = alpha_t[indexA] << shift, beta = beta_t[indexB] << shift, maxv = ctx->t.samples_clip[c][0];
	int p[4], q[4], n = chroma ? 2 : 4;
	for (int i = 0; i < n; i++) {
		if (ctx->t.px_shift) {
			p[i] = *(uint16_t *)(q0p - (i + 1) * step);
			q[i] = *(uint16_t *)(q0p + i * step);
		} else {
			p[i] = q0p[-(i + 1) * step];
			q[i] = q0p[i * step];
		}
	}
	if (!(abs(p[0] - q[0]) < alpha && abs(p[1] - p[0]) < beta && abs(q[1] - q[0]) < beta))
		return;
	int pf[3] = {p[0], p[1], chroma ? 0 : p[2]}, qf[3] = {q[0], q[1], chroma ? 0 : q[2]};
	int ap = chroma ? 0 : abs(p[2] - p[0]), aq = chroma ? 0 : abs(q[2] - q[0]);
	if (bS < 4) {
		int tC0 = tC0_t[bS - 1][indexA] << shift;
		int tC = chroma ? tC0 + 1 : tC0 + (ap < beta) + (aq < beta);
		int delta = clip3(-tC, tC, (((q[0] - p[0]) * 4) + (p[1] - q[1]) + 4) >> 3);
		pf[0] = clip3(0, maxv, p[0] + delta);
		qf[0] = clip3(0, maxv, q[0] - delta);
		if (!chroma && ap < beta)
			pf[1] = p[1] + clip3(-tC0, tC0, (p[2] + ((p[0] + q[0] + 1) >> 1) - (p[1] * 2)) >> 1);
		if (!chroma && aq < beta)
			qf[1] = q[1] + clip3(-tC0, tC0, (q[2] + ((p[0] + q[0] + 1) >> 1) - (q[1] * 2)) >> 1);
	} else {
		if (!chroma && ap < beta && abs(p[0] - q[0]) < ((alpha >> 2) + 2)) {
			pf[0] = (p[2] + 2 * p[1] + 2 * p[0] + 2 * q[0] + q[1] + 4) >> 3;
			pf[1] = (p[2] + p[1] + p[0] + q[0] + 2) >> 2;
			pf[2] = (2 * p[3] + 3 * p[2] + p[1] + p[0] + q[0] + 4) >> 3;
		} else {
			pf[0] = (2 * p[1] + p[0] + q[1] + 2) >> 2;
		}
		if (!chroma && aq < beta && abs(p[0] - q[0]) < ((alpha >> 2) + 2)) {
			qf[0] = (p[1] + 2 * p[0] + 2 * q[0] + 2 * q[1] + q[2] + 4) >> 3;
			qf[1] = (p[0] + q[0] + q[1] + q[2] + 2) >> 2;
			qf[2] = (2 * q[3] + 3 * q[2] + q[1] + q[0] + p[0] + 4) >> 3;
		} else {
			qf[0] = (2 * q[1] + q[0] + p[1] + 2) >> 2;
		}
	}
	for (int i = 0; i < (chroma ? 2 : 3); i++) {
		if (ctx->t.px_shift) {
			*(uint16_t *)(q0p - (i + 1) * step) = pf[i];
			*(uint16_t *)(q0p + i * step) = qf[i];
		} else {
			q0p[-(i + 1) * step] = pf[i];
			q0p[i * step] = qf[i];
		}
	}
}

/**
 * Filters a luma or chroma edge of a macroblock (8.7.1) at (xE, yE) from its
 * top-left sample (xI, yI), dy being 2 in field mode.
 */
static void mbaff_edge(Edge264MvcContext *ctx, int currPic, int xI, int yI, int vertical, int chroma, int xE, int yE, int dy) {
	int CAT = ctx->t.ChromaArrayType;
	int subW = chroma ? 2 : 1, subH = chroma && CAT == 1 ? 2 : 1;
	int xP = xI / subW, yP = (yI + subH - 1) / subH;
	int nE = vertical ? (chroma ? ctx->t.mb_height_C : 16) : (chroma ? 8 : 16);
	size_t strideY = ctx->t.stride[0], strideC = ctx->t.stride[1];
	int px = ctx->t.px_shift;
	for (int iCbCr = 0; iCbCr < (chroma ? 2 : 1); iCbCr++) {
		uint8_t *base = ctx->t.samples_buffers[currPic] + (chroma ? PLANE_C(&ctx->t, currPic) + iCbCr * ctx->t.stride_Cr : 0);
		size_t stride = chroma ? strideC : strideY;
		MbaffSample lp = {}, lq = {};
		int bS = 0;
		for (int k = 0; k < nE; k++) {
			int xq, yq, xp, yp; // sample q0 and p0 of the plane
			if (vertical) {
				xq = xP + xE, yq = yP + dy * k;
				xp = xq - 1, yp = yq;
			} else {
				xq = xP + k, yq = yP + dy * yE - (yE & 1);
				xp = xq, yp = yP + dy * (yE - 1) - (yE & 1);
			}
			// the luma samples p0 and q0 whose bS a chroma edge takes (8.7.2), in the
			// same field, which also tell the macroblocks of the chroma samples
			int lxq = xq, lyq = yq, lxp = xp, lyp = yp;
			if (chroma) {
				lxq = xq * 2;
				lyq = subH == 2 ? (yq >> 1) * 4 + (yq & 1) : yq;
				lxp = vertical ? lxq - 1 : lxq;
				lyp = vertical ? lyq : lyq - dy;
			}
			// bS changes with the blocks of p0 and q0 only
			MbaffSample p = mbaff_sample(ctx, lxp, lyp), q = mbaff_sample(ctx, lxq, lyq);
			if (p.m != lp.m || p.blk != lp.blk || q.m != lq.m || q.blk != lq.blk)
				bS = mbaff_bS(p, q, vertical), lp = p, lq = q;
			uint8_t *q0p = base + (size_t)yq * stride + ((size_t)xq << px);
			ssize_t step = vertical ? (1 << px) : (ssize_t)(dy * stride);
			mbaff_filter(ctx, q0p, step, bS, chroma, iCbCr, p.m, q.m);
		}
	}
}

static noinline void deblock_mbaff_picture(Edge264MvcContext *ctx, int currPic) {
	int w = ctx->t.pic_width_in_mbs, h = ctx->t.pic_height_in_mbs;
	int CAT = ctx->t.ChromaArrayType;
	size_t strideY = ctx->t.stride[0], strideC = ctx->t.stride[1];
	for (int addr = 0; addr < w * h; addr++) {
		int px = (addr >> 1) % w, py = (addr >> 1) / w, bot = addr & 1;
		const Edge264MvcMacroblock *m = ctx->t.mb_buffer + px + (py * 2 + bot) * (w + 1);
		if (!m->filter_edges)
			continue;
		int field = m->f.mb_field_decoding_flag, dy = 1 + field;
		int xI = px * 16, yI = py * 32 + (field ? bot : bot * 16);
		int t8 = m->f.transform_size_8x8_flag;
		int left = m->filter_edges & 1, top = m->filter_edges >> 1 & 1;
		// a top frame macroblock below a field pair filters its top edge twice in field mode
		int fieldA = left ? (ctx->t.mb_buffer + px - 1 + py * 2 * (w + 1))->f.mb_field_decoding_flag : field;
		int fieldB = top && (field || !bot) ? (ctx->t.mb_buffer + px + (py * 2 - 1) * (w + 1))->f.mb_field_decoding_flag : field;
		int top_twice = top && !field && !bot && fieldB;
		
		// a macroblock without edges to pairs of the other kind deblocks as one of a
		// frame or field picture (with the same rows of field macroblocks above
		// and left of a field macroblock)
		if (fieldA == field && fieldB == field) {
			ctx->_mb = (Edge264MvcMacroblock *)m;
			ctx->t.field_pic_flag = field;
			ctx->t.bottom_field_flag = field & bot;
			ctx->t.stride[0] = strideY << field;
			ctx->t.stride[1] = ctx->t.stride[2] = strideC << field;
			ctx->deblock_offB = (w + 1) << field;
			int rowC = CAT == 2 ? yI : (yI + 1) >> 1; // 4:0:0 keeps a neutral plane of 4:2:0
			ctx->samples_mb[0] = ctx->t.samples_buffers[currPic] + ((size_t)xI << ctx->t.px_shift) + (size_t)yI * strideY;
			ctx->samples_mb[1] = ctx->t.samples_buffers[currPic] + PLANE_C(&ctx->t, currPic) + ((size_t)(xI >> 1) << ctx->t.px_shift) + (size_t)rowC * strideC;
			ctx->samples_mb[2] = ctx->samples_mb[1] + ctx->t.stride_Cr;
			deblock_mb(ctx);
			continue;
		}
		ctx->t.field_pic_flag = 0;
		ctx->t.bottom_field_flag = 0;
		ctx->t.stride[0] = strideY;
		ctx->t.stride[1] = ctx->t.stride[2] = strideC;
		for (int chroma = 0; chroma < (CAT == 1 || CAT == 2 ? 2 : 1); chroma++) {
			if (left)
				mbaff_edge(ctx, currPic, xI, yI, 1, chroma, 0, 0, dy);
			if (!chroma) {
				if (!t8)
					mbaff_edge(ctx, currPic, xI, yI, 1, 0, 4, 0, dy);
				mbaff_edge(ctx, currPic, xI, yI, 1, 0, 8, 0, dy);
				if (!t8)
					mbaff_edge(ctx, currPic, xI, yI, 1, 0, 12, 0, dy);
			} else {
				mbaff_edge(ctx, currPic, xI, yI, 1, 1, 4, 0, dy);
			}
			if (top_twice) {
				mbaff_edge(ctx, currPic, xI, yI, 0, chroma, 0, 0, 2);
				mbaff_edge(ctx, currPic, xI, yI, 0, chroma, 0, 1, 2);
			} else if (top) {
				mbaff_edge(ctx, currPic, xI, yI, 0, chroma, 0, 0, dy);
			}
			if (!chroma) {
				if (!t8)
					mbaff_edge(ctx, currPic, xI, yI, 0, 0, 0, 4, dy);
				mbaff_edge(ctx, currPic, xI, yI, 0, 0, 0, 8, dy);
				if (!t8)
					mbaff_edge(ctx, currPic, xI, yI, 0, 0, 0, 12, dy);
			} else {
				mbaff_edge(ctx, currPic, xI, yI, 0, 1, 0, 4, dy);
				if (CAT == 2) {
					mbaff_edge(ctx, currPic, xI, yI, 0, 1, 0, 8, dy);
					mbaff_edge(ctx, currPic, xI, yI, 0, 1, 0, 12, dy);
				}
			}
		}
	}
	ctx->t.field_pic_flag = 0;
	ctx->t.bottom_field_flag = 0;
	ctx->t.stride[0] = strideY;
	ctx->t.stride[1] = ctx->t.stride[2] = strideC;
	ctx->deblock_offB = w + 1;
}
