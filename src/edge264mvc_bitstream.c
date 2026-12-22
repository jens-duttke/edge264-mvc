/**
 * Parsing CAVLC and CABAC values (for 32 or 64 bit machines).
 */
#include "edge264mvc_internal.h"


/**
 * Extract nbytes from the bitstream and return them as big endian.
 * 
 * The process reads an unaligned 16-byte chunk and will not read past the last
 * aligned 16-byte chunk containing the last bytes before ctx->t.gb.end.
 */
static inline size_t get_bytes(Edge264MvcGetBits *gb, int nbytes)
{
	static const i8x16 shuf[8] = {
		{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, -1},
		{0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, -1},
		{0, 1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, -1},
		{0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, -1},
		{0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, -1},
		{0, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, -1},
		{0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, -1},
		{0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, -1},
	};
	
	// load 16 bytes without reading past aligned buffer boundaries
	const uint8_t *CPB = gb->CPB;
	const uint8_t *end = gb->end;
	intptr_t diff = CPB - end;
	u8x16 v;
	if (__builtin_expect(diff <= -14, 1)) {
		v = loadu128(CPB - 2);
	} else if (diff < 2) {
		const uint8_t *p = minp(CPB - 2, (uint8_t *)((uintptr_t)(end - 1) & -16));
		v = shrv128(shlv128(loadu128(p), p + 16 - end), min(14 + diff, 16));
	} else {
		gb->CPB = CPB + nbytes;
		return 0;
	}
	
	// make a bitmask for the positions of 00n (n<=3) escape sequences and iterate on it
	i8x16 eq0 = v == 0;
	u8x16 x = shr128(v, 2);
	i8x16 to_fix = eq0 & shrz128(eq0, 1) & shrz128(v <= 3, 2);
	if (SIZE_BIT == 32 ? ((i32x4)to_fix)[0] : ((i64x2)to_fix)[0]) {
		unsigned test = movemask(to_fix);
		unsigned three = movemask(x == 3);
		unsigned stop = test & ~three;
		if (stop) {
			int i = __builtin_ctz(stop);
			gb->end = CPB + i - 2;
			x &= ~shlv128(set8(-1), i);
		}
		unsigned mask = (1 << nbytes) - 1;
		for (unsigned esc = test & three; esc & mask; esc = (esc & (esc - 1)) >> 1) {
			int i = __builtin_ctz(esc);
			x = shuffle(x, shuf[i]);
			CPB++;
		}
	}
	
	// increment CPB and return the requested bytes in upper part of the result
	gb->CPB = CPB + nbytes;
	#if SIZE_BIT == 32
		return big_endian32(((i32x4)x)[0]);
	#elif SIZE_BIT == 64
		return big_endian64(((i64x2)x)[0]);
	#endif
}



/**
 * Read Exp-Golomb codes and bit sequences.
 *
 * History of versions and updates:
 * _ Removing all emulation_prevention_three_bytes beforehand to a buffer, then
 *   making 1~3 aligned reads depending on expected code size. The code for
 *   reading Exp-Golomb values is branchless, although the functions for long
 *   codes are quite complex.
 * _ Same as above but making 1~2 unaligned reads. It makes the code shorter
 *   and probably faster, but more complex to understand.
 * _ Removing emulation_prevention_three_bytes on the fly to a uint64_t cache
 *   with a shift count. This adds a test for refill each time a value is read
 *   (predicted not taken), but spares a full read/write pass on memory and
 *   needs zero buffer allocation. However it incurs some complexity to
 *   reassemble codes bigger than 32 bits.
 * _ Same as above but with a size_t[2] cache with shift count. It doubles the
 *   storage for 64 bit machines, and allows them to read any code size without
 *   an intermediate refill (pushing it as a tail call).
 * _ Same as above but using a trailing set bit instead of a shift variable.
 *   The main context then fits in 2 variables, which are easier to store in
 *   Global Register Variables.
 */
static noinline int refill(Edge264MvcGetBits *gb, int ret) {
	size_t bytes = get_bytes(gb, SIZE_BIT >> 3);
	int trailing_bit = ctz(gb->msb_cache); // [0..SIZE_BIT-1]
	gb->msb_cache = (gb->msb_cache ^ (size_t)1 << trailing_bit) | bytes >> (SIZE_BIT - 1 - trailing_bit);
	gb->lsb_cache = (bytes * 2 + 1) << trailing_bit;
	return ret;
}

static noinline int get_u1(Edge264MvcGetBits *gb) {
	int ret = gb->msb_cache >> (SIZE_BIT - 1);
	gb->msb_cache = shld(gb->lsb_cache, gb->msb_cache, 1);
	if (gb->lsb_cache <<= 1)
		return ret;
	return refill(gb, ret);
}

// Parses a 1~32-bit fixed size code
static noinline unsigned get_uv(Edge264MvcGetBits *gb, int v) {
	int ret = gb->msb_cache >> (SIZE_BIT - v);
	if (SIZE_BIT == 32 && __builtin_expect(v == 32, 0)) {
		gb->msb_cache = gb->lsb_cache;
		gb->lsb_cache = 0;
	} else {
		gb->msb_cache = shld(gb->lsb_cache, gb->msb_cache, v);
		gb->lsb_cache <<= v;
	}
	if (gb->lsb_cache)
		return ret;
	return refill(gb, ret);
}

// Parses a Exp-Golomb code in one read, up to 2^16-2 (2^32-2 on 64-bit machines)
static noinline unsigned get_ue16(Edge264MvcGetBits *gb, unsigned upper) {
	int v = clz(gb->msb_cache | (size_t)1 << (SIZE_BIT / 2)) * 2 + 1; // [1..SIZE_BIT-1]
	int ret = minu((gb->msb_cache >> (SIZE_BIT - v)) - 1, upper);
	gb->msb_cache = shld(gb->lsb_cache, gb->msb_cache, v);
	if (gb->lsb_cache <<= v)
		return ret;
	return refill(gb, ret);
}

// Parses a signed Exp-Golomb code in one read, from -2^15+1 to 2^15-1 (-2^31+1 to 2^31-1 on 64-bit machines)
static noinline int get_se16(Edge264MvcGetBits *gb, int lower, int upper) {
	int v = clz(gb->msb_cache | (size_t)1 << (SIZE_BIT / 2)) * 2 + 1; // [1..SIZE_BIT-1]
	unsigned ue = (gb->msb_cache >> (SIZE_BIT - v)) - 1;
	int ret = min(max((ue & 1) ? (ue >> 1) + 1 : -(ue >> 1), lower), upper);
	gb->msb_cache = shld(gb->lsb_cache, gb->msb_cache, v);
	if (gb->lsb_cache <<= v)
		return ret;
	return refill(gb, ret);
}

// Extensions to [0,2^32-2] and [-2^31+1,2^31-1] for 32-bit machines
#if SIZE_BIT == 32
	static noinline unsigned get_ue32(Edge264MvcGetBits *gb, unsigned upper) {
		int leadingZeroBits = clz(gb->msb_cache | 1); // [0..31]
		gb->msb_cache = shld(gb->lsb_cache, gb->msb_cache, leadingZeroBits);
		if (!(gb->lsb_cache <<= leadingZeroBits))
			refill(gb, 0);
		return minu(get_uv(gb, leadingZeroBits + 1) - 1, upper);
	}

	static noinline int get_se32(Edge264MvcGetBits *gb, int lower, int upper) {
		int leadingZeroBits = clz(gb->msb_cache | 1); // [0..31]
		gb->msb_cache = shld(gb->lsb_cache, gb->msb_cache, leadingZeroBits);
		if (!(gb->lsb_cache <<= leadingZeroBits))
			refill(gb, 0);
		unsigned ue = get_uv(gb, leadingZeroBits + 1) - 1;
		return min(max(ue & 1 ? (ue >> 1) + 1 : -(ue >> 1), lower), upper);
	}
#endif



/**
 * Read CABAC bins (9.3.3.2).
 * 
 * History of versions and updates:
 * _ Storing offset and range in two size_t variables, along with a
 *   counter to indicate how many extra bits are present in offset.
 *   range corresponds with the spec, and offset is shifted with extra
 *   least significant bits. It dramatically reduces the number of memory reads
 *   to refill offset compared to the specification, at the expense of more
 *   complex shift math.
 * _ Same as above but using the leading set bit of range instead of a
 *   variable to count the remaining bits in offset. range is now
 *   shifted along with offset. It requires one less memory load and
 *   shortens the dependency chain of critical function get_ae, thus improving
 *   overall performance.
 * _ Using a division instruction to get bypass bits ahead of time, since the
 *   process described in 9.3.3.2.3 is actually equivalent with a binary
 *   division. It is unclear whether it actually improves performance, but it
 *   looks very cool!
 * _ Storing offset and range in Global Register Variables (possible
 *   with GCC), since they account for a lot of reads/writes otherwise. It
 *   improves performance overall, and was later followed by the storage of
 *   CAVLC's context in GRVs. However the renormalization is now quite complex
 *   as it involves swapping CABAC and CAVLC in GRVs to fetch bits before
 *   inserting them into offset.
 * _ Increasing the range lower bound to trigger a refill from 256 to 512,
 *   to spare the refill test when parsing coeff_sign_flag. It was later
 *   abandoned since it required additional comments to explain divergence from
 *   specification.
 * _ Removing the dependency on CAVLC for renormalization, such that it can
 *   fetch bytes without restoring CAVLC's context. It spared a test for
 *   calling CAVLC's refill (not well predicted), thus improving performance.
 *   However the bypass division trick is now unavailable on 32 bit machines,
 *   since renormalization will now leave 25~32 bits in offset, but the
 *   algorithm needs at least 29 to remain simple.
 * _ Aligning range and offset on their most significant bit, with range always
 *   normalized, and marking the end of the valid bits in offset with a
 *   trailing set bit, as the caches of Exp-Golomb codes do. The states of all
 *   contexts are held along with their 4 values of rangeTabLPS (see
 *   cabac_next), so a bin needs a single load before the arithmetic, which is
 *   independent of range. The choice between MPS and LPS is made of conditional
 *   moves: the branch on the bin that follows is about as hard to predict, and
 *   its misprediction no longer throws away the arithmetic of that bin.
 *
 * range has its 9 bits in 63..55, and offset has the bits compared with it at
 * the same place, then the bits read ahead, then a set bit. offset is refilled
 * whenever its lower 32 bits are zero, so that at least 23 bits follow the
 * first 9, while a bin consumes at most 7.
 */
#define CABAC_RANGE_SHIFT 55
#define CABAC_NEEDS_REFILL(offset) __builtin_expect(!(uint32_t)(offset), 0)

/**
 * A context is held in 64 bits:
 * _ bits 0..6 are pStateIdx << 1 | !valMPS
 * _ bits 31..62 are rangeTabLPS[pStateIdx] for qCodIRangeIdx from 3 to 0, such
 *   that a left shift by qCodIRangeIdx * 8 aligns the value with range
 * cabac_next gives its next value, from its 7 lower bits after an LPS, and from
 * their complement to 255 after an MPS. The bin is then bit 0 of that index.
 */
static const uint64_t cabac_next[256] = {
	0x4058687800000001, 0x4058687800000000, 0x4058687800000000, 0x4058687800000001,
	0x4053e2f180000002, 0x4053e2f180000003, 0x404f5dec00000004, 0x404f5dec00000005,
	0x404f5dec00000004, 0x404f5dec00000005, 0x3a4754e180000008, 0x3a4754e180000009,
	0x3a4754e180000008, 0x3a4754e180000009, 0x37c3d05c8000000a, 0x37c3d05c8000000b,
	0x34c04c578000000c, 0x34c04c578000000d, 0x323d48530000000e, 0x323d48530000000f,
	0x2fba44cf00000010, 0x2fba44cf00000011, 0x2d37414b00000012, 0x2d37414b00000013,
	0x2d37414b00000012, 0x2d37414b00000013, 0x28b1bac380000016, 0x28b1bac380000017,
	0x28b1bac380000016, 0x28b1bac380000017, 0x26af37c000000018, 0x26af37c000000019,
	0x24acb4bd0000001a, 0x24acb4bd0000001b, 0x24acb4bd0000001a, 0x24acb4bd0000001b,
	0x21282fb70000001e, 0x21282fb70000001f, 0x21282fb70000001e, 0x21282fb70000001f,
	0x1f262d3400000020, 0x1f262d3400000021, 0x1f262d3400000020, 0x1f262d3400000021,
	0x1c22a8af00000024, 0x1c22a8af00000025, 0x1c22a8af00000024, 0x1c22a8af00000025,
	0x1aa0a6ac80000026, 0x1aa0a6ac80000027, 0x1aa0a6ac80000026, 0x1aa0a6ac80000027,
	0x181da2a80000002a, 0x181da2a80000002b, 0x181da2a80000002a, 0x181da2a80000002b,
	0x171c21260000002c, 0x171c21260000002d, 0x171c21260000002c, 0x171c21260000002d,
	0x159a9fa40000002e, 0x159a9fa40000002f, 0x14991da280000030, 0x14991da280000031,
	0x14991da280000030, 0x14991da280000031, 0x13981c2080000032, 0x13981c2080000033,
	0x12969b1f00000034, 0x12969b1f00000035, 0x12969b1f00000034, 0x12969b1f00000035,
	0x1195999d80000036, 0x1195999d80000037, 0x1195999d80000036, 0x1195999d80000037,
	0x1094981c00000038, 0x1094981c00000039, 0x1013971a8000003a, 0x1013971a8000003b,
	0x1013971a8000003a, 0x1013971a8000003b, 0x0f1295990000003c, 0x0f1295990000003d,
	0x0f1295990000003c, 0x0f1295990000003d, 0x0f1295990000003c, 0x0f1295990000003d,
	0x0e9194980000003e, 0x0e9194980000003f, 0x0d90939680000040, 0x0d90939680000041,
	0x0d90939680000040, 0x0d90939680000041, 0x0d0f929580000042, 0x0d0f929580000043,
	0x0d0f929580000042, 0x0d0f929580000043, 0x0d0f929580000042, 0x0d0f929580000043,
	0x0c0f119480000044, 0x0c0f119480000045, 0x0c0f119480000044, 0x0c0f119480000045,
	0x0b8e109380000046, 0x0b8e109380000047, 0x0b8e109380000046, 0x0b8e109380000047,
	0x0b8e109380000046, 0x0b8e109380000047, 0x0b0d901280000048, 0x0b0d901280000049,
	0x0b0d901280000048, 0x0b0d901280000049, 0x0b0d901280000048, 0x0b0d901280000049,
	0x0a8d0f118000004a, 0x0a8d0f118000004b, 0x0a8d0f118000004a, 0x0a8d0f118000004b,
	0x0a8d0f118000004a, 0x0a8d0f118000004b, 0x0a0c0e908000004c, 0x0a0c0e908000004d,
	0x0a0c0e908000004c, 0x0a0c0e908000004d, 0x010101010000007e, 0x010101010000007f,
	0x010101010000007f, 0x010101010000007e, 0x030384048000007d, 0x030384048000007c,
	0x030384048000007d, 0x030384048000007c, 0x030384850000007b, 0x030384850000007a,
	0x0304048580000079, 0x0304048580000078, 0x0384050580000077, 0x0384050580000076,
	0x0384850600000075, 0x0384850600000074, 0x0384858600000073, 0x0384858600000072,
	0x0404858680000071, 0x0404858680000070, 0x040506070000006f, 0x040506070000006e,
	0x048586070000006d, 0x048586070000006c, 0x048586878000006b, 0x048586878000006a,
	0x0506070800000069, 0x0506070800000068, 0x0506078880000067, 0x0506078880000066,
	0x0586878900000065, 0x0586878900000064, 0x0587080980000063, 0x0587080980000062,
	0x0607088a00000061, 0x0607088a00000060, 0x0607890a8000005f, 0x0607890a8000005e,
	0x0688098b0000005d, 0x0688098b0000005c, 0x07088a0b8000005b, 0x07088a0b8000005a,
	0x07090a8c00000059, 0x07090a8c00000058, 0x07898b0c80000057, 0x07898b0c80000056,
	0x080a0b8d80000055, 0x080a0b8d80000054, 0x088a8c8e00000053, 0x088a8c8e00000052,
	0x090b0d0f00000051, 0x090b0d0f00000050, 0x098b8d8f8000004f, 0x098b8d8f8000004e,
	0x0a0c0e908000004d, 0x0a0c0e908000004c, 0x0a8d0f118000004b, 0x0a8d0f118000004a,
	0x0b0d901280000049, 0x0b0d901280000048, 0x0b8e109380000047, 0x0b8e109380000046,
	0x0c0f119480000045, 0x0c0f119480000044, 0x0d0f929580000043, 0x0d0f929580000042,
	0x0d90939680000041, 0x0d90939680000040, 0x0e9194980000003f, 0x0e9194980000003e,
	0x0f1295990000003d, 0x0f1295990000003c, 0x1013971a8000003b, 0x1013971a8000003a,
	0x1094981c00000039, 0x1094981c00000038, 0x1195999d80000037, 0x1195999d80000036,
	0x12969b1f00000035, 0x12969b1f00000034, 0x13981c2080000033, 0x13981c2080000032,
	0x14991da280000031, 0x14991da280000030, 0x159a9fa40000002f, 0x159a9fa40000002e,
	0x171c21260000002d, 0x171c21260000002c, 0x181da2a80000002b, 0x181da2a80000002a,
	0x199f24aa80000029, 0x199f24aa80000028, 0x1aa0a6ac80000027, 0x1aa0a6ac80000026,
	0x1c22a8af00000025, 0x1c22a8af00000024, 0x1da42b3180000023, 0x1da42b3180000022,
	0x1f262d3400000021, 0x1f262d3400000020, 0x21282fb70000001f, 0x21282fb70000001e,
	0x22aab23a0000001d, 0x22aab23a0000001c, 0x24acb4bd0000001b, 0x24acb4bd0000001a,
	0x26af37c000000019, 0x26af37c000000018, 0x28b1bac380000017, 0x28b1bac380000016,
	0x2ab43dc700000015, 0x2ab43dc700000014, 0x2d37414b00000013, 0x2d37414b00000012,
	0x2fba44cf00000011, 0x2fba44cf00000010, 0x323d48530000000f, 0x323d48530000000e,
	0x34c04c578000000d, 0x34c04c578000000c, 0x37c3d05c8000000b, 0x37c3d05c8000000a,
	0x3a4754e180000009, 0x3a4754e180000008, 0x3dcb596680000007, 0x3dcb596680000006,
	0x404f5dec00000005, 0x404f5dec00000004, 0x4053e2f180000003, 0x4053e2f180000002,
};

static noinline uint64_t refill_offset(Edge264MvcContext * restrict ctx, uint64_t offset, int bytes) {
	int pos = __builtin_ctzll(offset); // [bytes*8-1..63]
	uint64_t bits = (uint64_t)get_bytes(&ctx->t.gb, bytes) >> (SIZE_BIT - bytes * 8);
	return (offset ^ (uint64_t)1 << pos) | (bits * 2 + 1) << (pos - bytes * 8);
}

/**
 * The engine on range and offset held by the caller in local variables, which
 * the loops decoding most bins (residual blocks) keep in registers across bins,
 * as they take their addresses in these always_inline functions only. Kept in
 * ctx->t.gb (get_ae_inline, get_bypass), they went through memory at every bin,
 * adding a store-to-load round trip to the dependency chain from bin to bin.
 * The value of the context may be loaded ahead of a branch by the caller.
 */
static always_inline int get_ae_state(Edge264MvcContext * restrict ctx, int ctxIdx, uint64_t state, uint64_t *prange, uint64_t *poffset) {
	uint64_t range = *prange;
	uint64_t offset = *poffset;
	uint64_t rangeLPS = state << (range >> 58 & 24) & (uint64_t)255 << CABAC_RANGE_SHIFT;
	range -= rangeLPS;
	uint64_t mps; // -1 for the most probable symbol, 0 for the least probable one
	#ifdef __x86_64__ // compilers turn the C version into a branch
		uint64_t diff = offset;
		__asm__("subq %[range], %[diff]\n\t"
			"cmovcq %[offset], %[diff]\n\t"
			"cmovncq %[rangeLPS], %[range]\n\t"
			"sbbq %[mps], %[mps]"
			: [diff] "+&r" (diff), [range] "+&r" (range), [mps] "=&r" (mps)
			: [offset] "r" (offset), [rangeLPS] "r" (rangeLPS) : "cc");
		offset = diff;
	#else
		mps = -(uint64_t)(offset < range);
		offset = mps ? offset : offset - range;
		range = mps ? range : rangeLPS;
	#endif
	int shift = __builtin_clzll(range);
	int next = (uint8_t)(state ^ mps);
	range <<= shift;
	offset <<= shift;
	ctx->cabac[ctxIdx] = cabac_next[next];
	if (CABAC_NEEDS_REFILL(offset))
		offset = refill_offset(ctx, offset, 4);
	*prange = range;
	*poffset = offset;
	return next & 1;
}

static always_inline int get_ae_regs(Edge264MvcContext * restrict ctx, int ctxIdx, uint64_t *prange, uint64_t *poffset) {
	return get_ae_state(ctx, ctxIdx, ctx->cabac[ctxIdx], prange, poffset);
}

static always_inline int get_bypass_regs(Edge264MvcContext * restrict ctx, uint64_t *prange, uint64_t *poffset) {
	uint64_t half = *prange >> 1;
	uint64_t offset = *poffset;
	int binVal = offset >= half;
	offset = (binVal ? offset - half : offset) << 1;
	if (CABAC_NEEDS_REFILL(offset))
		offset = refill_offset(ctx, offset, 4);
	*poffset = offset;
	return binVal;
}

/**
 * Reads the bypass bins of a number binarized as a unary prefix, then as many
 * suffix bits plus k0 (UEGk, 9.3.2.3), then a sign bit, from a single division
 * giving n bins. Returns the suffix value (without the offset due to the prefix)
 * and sets *pk to k0 plus the number of ones in the prefix (at most kmax).
 */
static always_inline int get_bypass_uegk(Edge264MvcContext * restrict ctx, int n, int k0, int kmax, uint64_t *prange, uint64_t *poffset) {
	uint64_t offset = *poffset;
	for (int pos; (pos = __builtin_ctzll(offset)) > CABAC_RANGE_SHIFT - 1 - n;)
		offset = refill_offset(ctx, offset, min(pos >> 3, SIZE_BIT / 8));
	uint64_t range = *prange >> n;
	uint64_t quo = offset / range; // contains n bypass bins in lsb
	uint64_t rem = offset % range;
	int k = __builtin_clzll(~quo << (64 - n) | (uint64_t)1 << (63 - (kmax - k0)));
	int unused = n - k * 2 - 2 - k0;
	k += k0;
	int val = (1 << k) + ((unsigned)(quo >> unused >> 1) & ((1 << k) - 1));
	val = (quo & (uint64_t)1 << unused) ? -val : val;
	offset = ((quo & (((uint64_t)1 << unused) - 1)) * range + rem) << (n - unused);
	if (CABAC_NEEDS_REFILL(offset))
		offset = refill_offset(ctx, offset, 4);
	*poffset = offset;
	return val;
}

static inline int get_ae_inline(Edge264MvcContext * restrict ctx, int ctxIdx) {
	uint64_t range = ctx->t.gb.range;
	uint64_t offset = ctx->t.gb.offset;
	int binVal = get_ae_regs(ctx, ctxIdx, &range, &offset);
	ctx->t.gb.range = range;
	ctx->t.gb.offset = offset;
	return binVal;
}

static noinline int get_ae(Edge264MvcContext * restrict ctx, int ctxIdx) {
	return get_ae_inline(ctx, ctxIdx);
}

static int cabac_start(Edge264MvcContext *ctx) {
	// reclaim bits from cache while realigning with CPB on a byte boundary
	#if SIZE_BIT == 64
	int extra_bits = SIZE_BIT - 1 - ctz(ctx->t.gb.lsb_cache) + 8; // leave a byte for the trailing set bit
	while (extra_bits >= 8) {
		int32_t i = 0;
		if (ctx->t.gb.CPB <= ctx->t.gb.end)
			memcpy(&i, ctx->t.gb.CPB - 4, 4);
		ctx->t.gb.CPB -= 1 + ((big_endian32(i) & 0xffffff) == 3);
		extra_bits -= 8;
	}
	uint64_t offset = (shld(ctx->t.gb.lsb_cache, ctx->t.gb.msb_cache, extra_bits & 7) & -256) | 128;
	#else
	uint64_t offset = (uint64_t)ctx->t.gb.msb_cache << 32 | ctx->t.gb.lsb_cache;
	offset <<= (63 - __builtin_ctzll(offset)) & 7;
	#endif
	// cabac_alignment_one_bit is non-normative padding: the spec writes it as 1s,
	// but it carries no decodable information and ffmpeg does not verify it - it
	// just byte-aligns and starts the arithmetic engine. Verifying the bits are all
	// 1s here wrongly rejected streams that pad otherwise (every slice returned
	// EBADMSG, decoded 0 macroblocks, and the undelivered pictures then overflowed
	// the DPB into a mid-stream stall). Accept the byte-aligned position regardless;
	// a genuinely misparsed header still fails later (slice-data / end checks, and
	// the conformance suite). Verified byte-identical to ffmpeg on such a stream.
	uint64_t range = (uint64_t)510 << CABAC_RANGE_SHIFT;
	ctx->t.gb.range = range;
	ctx->t.gb.offset = (offset < range) ? offset : range | (offset & -offset); // protection against invalid bitstream
	return 0;
}

static int cabac_terminate(Edge264MvcContext *ctx) {
	uint64_t range = ctx->t.gb.range - ((uint64_t)2 << CABAC_RANGE_SHIFT);
	uint64_t offset = ctx->t.gb.offset;
	if (offset < range) {
		int shift = __builtin_clzll(range); // 0..1
		offset <<= shift;
		if (CABAC_NEEDS_REFILL(offset))
			offset = refill_offset(ctx, offset, 4);
		ctx->t.gb.range = range << shift;
		ctx->t.gb.offset = offset;
		return 0;
	} else {
		// reclaim the bits read ahead minus alignment bits, then refill the caches
		int extra = CABAC_RANGE_SHIFT - 1 - __builtin_ctzll(offset);
		offset <<= 9 + (extra & 7);
		#if SIZE_BIT == 32
			ctx->t.gb.msb_cache = offset >> 32;
			if ((ctx->t.gb.lsb_cache = offset))
				return 1;
		#else
			ctx->t.gb.msb_cache = offset;
		#endif
		return refill(&ctx->t.gb, 1);
	}
}



/**
 * Initialise CABAC's context variables using vector code (9.3.1.1), but for the
 * lookup of the values of rangeTabLPS that they hold.
 */
static void cabac_init(Edge264MvcContext *ctx) {
	i8x16 mul = set16(max(ctx->t.QP[0] - ctx->t.QpBdOffset_Y, 0) + 4096); // SliceQPY, QP[0] being QP'Y
	i8x16 c1 = set8(1), c64 = set8(64), c126 = set8(126);
	const i8x16 *src = (i8x16 *)cabac_context_init[ctx->t.cabac_init_idc];
	// those from 460 are for Cb and Cr in 4:4:4
	int count = ctx->t.ChromaArrayType < 3 ? 464 : 1024;
	for (uint64_t *dst = ctx->cabac; dst < ctx->cabac + count; dst += 16, src += 2) {
		i16x8 sum0 = maddxbs(mul, src[0]) >> 4;
		i16x8 sum1 = maddxbs(mul, src[1]) >> 4;
		i8x16 min = minu8(packus16(sum0, sum1), c126);
		i8x16 mask = c64 > min;
		i8x16 preCtxState = maxu8(min, c1);
		i8x16 pStateIdx = preCtxState ^ mask;
		union { uint8_t q[16]; i8x16 v; } state = {.v = ((pStateIdx + pStateIdx) & 127) - mask}; // pStateIdx << 1 | !valMPS
		for (int i = 0; i < 16; i++)
			dst[i] = cabac_next[state.q[i] < 2 ? state.q[i] + 2 : 257 - state.q[i]]; // from a neighbouring state
	}
}
