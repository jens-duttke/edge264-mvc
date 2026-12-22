/**
 * The memory a slice is decoded in.
 *
 * Decoding many pictures at once is bound by the bandwidth of the memory: the
 * samples and macroblocks of a picture were last used many pictures ago, so
 * writing them in place first reads every cache line, then evicts it. The
 * slices of most streams rather decode in small buffers that belong to their
 * thread and stay in its L2 cache:
 * _ the last rows of macroblocks (mb_window);
 * _ the samples of the last two rows (row_samples), which go to the frame once
 *   final, with stores that bypass the caches.
 * The buffers have the layout of the frame, so that the code decoding a
 * macroblock works on either.
 */
#include "edge264mvc_internal.h"



/**
 * Points samples_mb to the current macroblock.
 */
static always_inline void locate_samples(Edge264MvcContext *c, int currPic) {
	uint8_t *luma = c->row_samples[c->mby & 1], *chroma;
	if (luma) {
		chroma = luma + c->row_samples_C;
	} else {
		luma = c->t.samples_buffers[currPic] + c->mby * c->t.stride[0] * 16;
		chroma = c->t.samples_buffers[currPic] + c->mby * c->t.stride[1] * c->t.mb_height_C + PLANE_C(&c->t, currPic);
	}
	c->samples_mb[0] = luma + c->mbx * c->t.mbw_Y;
	c->samples_mb[1] = chroma + c->mbx * c->t.mbw_C;
	c->samples_mb[2] = c->samples_mb[1] + c->t.stride_Cr;
}

/**
 * Deblock the macroblocks [from, to) of frame currPic in raster order.
 */
static void deblock_range(Edge264MvcContext *c, int currPic, int from, int to) {
	if ((unsigned)from >= (unsigned)to)
		return;
	c->mby = (unsigned)from / (unsigned)c->t.pic_width_in_mbs;
	c->mbx = (unsigned)from % (unsigned)c->t.pic_width_in_mbs;
	locate_samples(c, currPic);
	c->_mb = c->mb_base + c->mbx + c->mby * (c->t.pic_width_in_mbs + 1);
	for (int addr = from; addr < to; addr++) {
		deblock_mb(c);
		c->_mb++;
		c->mbx++;
		c->samples_mb[0] += c->t.mbw_Y;
		c->samples_mb[1] += c->t.mbw_C;
		c->samples_mb[2] += c->t.mbw_C;
		if (c->mbx >= c->t.pic_width_in_mbs) {
			c->_mb++;
			c->mbx = 0;
			c->mby++;
			locate_samples(c, currPic);
		}
	}
}



/**
 * The window of macroblocks of a worker holds the last rows of the slice it
 * decodes, with the same layout as the macroblock array of a frame (a row of
 * width + 1 macroblocks, the last one unavailable), so that the neighbours are
 * at the same offsets in both. mb_base is where the array would start for the
 * offsets of these rows. It holds MB_WINDOW_ROWS rows after one of guard (see
 * alloc_frame), and once it is full the last two rows go back to its start, as
 * deblocking a row (a row behind decoding) reads the one above it.
 *
 * It suits a slice that deblocks its macroblocks while decoding them. The
 * macroblocks around its ends go through the array of the frame: those above
 * and left of the first one are copied from there, for deblocking, and the last
 * ones are copied there for the next slice (store_mb_window).
 */
static void open_mb_window(Edge264MvcContext *c, int slot) {
	Edge264MvcDecoder *dec = c->d;
	int stride = c->t.pic_width_in_mbs + 1, guard = stride + 1;
	c->mb_base = c->t.mb_buffer;
	c->mb_window_row = -1;
	if (dec->mb_window_widths[slot] != stride) {
		if (dec->mb_window_allocs[slot])
			aligned_free(dec->mb_window_allocs[slot]);
		int n = guard + MB_WINDOW_ROWS * stride;
		Edge264MvcMacroblock *w = dec->mb_window_allocs[slot] = aligned_malloc(64, n * sizeof(*w));
		dec->mb_window_widths[slot] = w ? stride : 0;
		if (!w) // decode in the array of the frame
			return;
		for (int i = 0; i < n; i++)
			w[i] = unavail_mb;
	}
	int first = c->t.first_mb_in_slice, width = stride - 1;
	int x = (unsigned)first % (unsigned)width, y = (unsigned)first / (unsigned)width;
	c->mb_window_row = 1;
	c->mb_base = (Edge264MvcMacroblock *)dec->mb_window_allocs[slot] + guard - (y - 1) * stride;
	if (c->t.disable_deblocking_filter_idc == 0) {
		if (y > 0)
			memcpy(c->mb_base + (y - 1) * stride + x, c->t.mb_buffer + (y - 1) * stride + x, (width - x) * sizeof(*c->_mb));
		if (x > 0)
			memcpy(c->mb_base + y * stride, c->t.mb_buffer + y * stride, x * sizeof(*c->_mb));
	}
}

// Copies the macroblocks [from, to) of the window to the array of the frame,
// and continues there.
static void store_mb_window(Edge264MvcContext *c, int from, int to) {
	int width = c->t.pic_width_in_mbs;
	for (int addr = from; addr < to;) {
		int n = min(width - addr % width, to - addr);
		int off = addr % width + addr / width * (width + 1);
		memcpy(c->t.mb_buffer + off, c->mb_base + off, n * sizeof(*c->_mb));
		addr += n;
	}
	c->mb_base = c->t.mb_buffer;
	c->mb_window_row = -1;
}

// Moves the last two rows of a full window to its start (see open_mb_window).
static noinline void slide_mb_window(Edge264MvcContext *ctx) {
	int stride = ctx->t.pic_width_in_mbs + 1, rows = MB_WINDOW_ROWS - 2;
	Edge264MvcMacroblock *start = ctx->_mb - MB_WINDOW_ROWS * stride;
	memcpy(start, start + rows * stride, 2 * stride * sizeof(*start));
	ctx->_mb -= rows * stride;
	ctx->mb_base -= rows * stride;
	ctx->mb_window_row = 2;
}



/**
 * The rows of samples are decoded alternately in two buffers of one row, each
 * after ROW_GUARD lines for the end of the row above. A row is deblocked after
 * the row below it is decoded, from samples not deblocked, thus the lines of
 * the guard are:
 * _ while decoding the row, the last line of the row above for intra prediction
 *   (deblocked later);
 * _ then, for its own deblocking, the last lines of the row above, deblocked.
 *
 * out_Y and out_C are the first lines not written to the frame yet. Deblocking
 * a row may change the last 3 lines above it (or 1 line of subsampled chroma),
 * so they are written with it.
 */
#define ROW_GUARD 4
#define STREAM_MIN_SIZE 700000 // luma bytes, between 480p and 720p
#if defined(__SSE2__)
	#define STREAM_ROWS 1
#else
	#define STREAM_ROWS 0
#endif

static noinline void open_row_samples(Edge264MvcContext *c, int slot, int currPic) {
	Edge264MvcDecoder *dec = c->d;
	c->row_samples[0] = c->row_samples[1] = NULL;
	size_t sY = c->t.stride[0], sC = c->t.stride[1];
	c->col_base = c->t.col_buffer;
	uint8_t *pic = c->t.samples_buffers[currPic];
	if (!STREAM_ROWS || c->mb_window_row < 0 || (((uintptr_t)pic | c->t.plane_size_Y) & 15) || ((sY | sC) & 15))
		return;
	int hC = c->t.mb_height_C;
	size_t size_Y = 64 + (ROW_GUARD + 16) * sY, size = (size_Y + 64 + (ROW_GUARD + hC) * sC + 127) & -64;
	if (dec->row_samples_sizes[slot] < size) {
		if (dec->row_samples_allocs[slot])
			aligned_free(dec->row_samples_allocs[slot]);
		// (a row of Edge264MvcColMb takes 2 bytes per column of samples)
		dec->row_samples_allocs[slot] = aligned_malloc(64, size * 2 + ((sY * 2 + 63) & -64));
		dec->row_samples_sizes[slot] = dec->row_samples_allocs[slot] ? size : 0;
		if (!dec->row_samples_allocs[slot]) // decode in the frame
			return;
		memset(dec->row_samples_allocs[slot], 0, size * 2);
	}
	c->row_samples[0] = (uint8_t *)dec->row_samples_allocs[slot] + 64 + ROW_GUARD * sY;
	c->row_samples[1] = c->row_samples[0] + size;
	c->row_samples_C = 16 * sY + 64 + ROW_GUARD * sC;
	
	// load the samples of the preceding slices around the first macroblock
	int first = c->t.first_mb_in_slice, width = c->t.pic_width_in_mbs;
	int x = (unsigned)first % (unsigned)width, y = (unsigned)first / (unsigned)width;
	uint8_t *luma = c->row_samples[y & 1], *chroma = luma + c->row_samples_C;
	const uint8_t *src_Y = pic + y * 16 * sY, *src_C = pic + c->t.plane_size_Y + y * hC * sC;
	int filter = c->t.disable_deblocking_filter_idc != 1 && y > 0;
	if (filter) {
		memcpy(luma - ROW_GUARD * sY, src_Y - ROW_GUARD * sY, ROW_GUARD * sY);
		memcpy(chroma - ROW_GUARD * sC, src_C - ROW_GUARD * sC, ROW_GUARD * sC);
	}
	for (int l = 0; x > 0 && l < 16; l++)
		memcpy(luma + l * sY, src_Y + l * sY, x * c->t.mbw_Y);
	for (int l = 0; x > 0 && l < hC; l++) {
		memcpy(chroma + l * sC, src_C + l * sC, x * c->t.mbw_C);
		memcpy(chroma + l * sC + c->t.stride_Cr, src_C + l * sC + c->t.stride_Cr, x * c->t.mbw_C);
	}
	c->out_Y = y * 16 - (filter ? 3 : 0);
	if (c->t.col_buffer) {
		c->row_cols = (Edge264MvcColMb *)((uint8_t *)dec->row_samples_allocs[slot] + size * 2);
		c->row_cols_start = x;
		c->col_base = c->row_cols - y * (width + 1);
	}
	c->out_C = c->t.ChromaArrayType == 0 ? INT_MAX : // the frame already has the values of monochrome
		y * hC - (filter ? (c->t.ChromaArrayType == 3 ? 3 : 1) : 0);
}

/**
 * Writes size bytes to the frame without reading their cache lines first, unless
 * the pictures are so small that they rather stay in the last level cache.
 * Both pointers and size are multiples of 16 bytes.
 */
static always_inline void stream_samples(uint8_t *dst, const uint8_t *src, size_t size, int stream) {
	if (!stream) {
		memcpy(dst, src, size);
		return;
	}
	#if STREAM_ROWS
		const uint8_t *end = src + size;
		for (; src < end && ((uintptr_t)dst & 63); src += 16, dst += 16)
			_mm_stream_si128((__m128i *)dst, _mm_load_si128((const __m128i *)src));
		for (; end - src >= 64; src += 64, dst += 64) {
			#ifdef __AVX__
				__m256i v0 = _mm256_loadu_si256((const __m256i *)src);
				__m256i v1 = _mm256_loadu_si256((const __m256i *)(src + 32));
				_mm256_stream_si256((__m256i *)dst, v0);
				_mm256_stream_si256((__m256i *)(dst + 32), v1);
			#else
				__m128i v0 = _mm_load_si128((const __m128i *)src);
				__m128i v1 = _mm_load_si128((const __m128i *)(src + 16));
				__m128i v2 = _mm_load_si128((const __m128i *)(src + 32));
				__m128i v3 = _mm_load_si128((const __m128i *)(src + 48));
				_mm_stream_si128((__m128i *)dst, v0);
				_mm_stream_si128((__m128i *)(dst + 16), v1);
				_mm_stream_si128((__m128i *)(dst + 32), v2);
				_mm_stream_si128((__m128i *)(dst + 48), v3);
			#endif
		}
		for (; src < end; src += 16, dst += 16)
			_mm_stream_si128((__m128i *)dst, _mm_load_si128((const __m128i *)src));
	#endif
}

// Writes the lines up to end_Y and end_C, all in the buffer of row y or its guard.
static void write_row_samples(Edge264MvcContext *c, int currPic, int y, int end_Y, int end_C) {
	uint8_t *pic = c->t.samples_buffers[currPic];
	size_t sY = c->t.stride[0], sC = c->t.stride[1];
	const uint8_t *luma = c->row_samples[y & 1], *chroma = luma + c->row_samples_C;
	int stream = c->t.plane_size_Y >= STREAM_MIN_SIZE;
	if (end_Y > c->out_Y) {
		stream_samples(pic + c->out_Y * sY, luma + (c->out_Y - y * 16) * (ssize_t)sY, (end_Y - c->out_Y) * sY, stream);
		c->out_Y = end_Y;
	}
	if (end_C > c->out_C) {
		stream_samples(pic + c->t.plane_size_Y + c->out_C * sC, chroma + (c->out_C - y * c->t.mb_height_C) * (ssize_t)sC, (end_C - c->out_C) * sC, stream);
		c->out_C = end_C;
	}
}

// Writes the Edge264MvcColMb of row y up to macroblock end.
static void write_row_cols(Edge264MvcContext *c, int y, int end) {
	if (!c->t.col_buffer)
		return;
	int x = c->row_cols_start;
	stream_samples((uint8_t *)(c->t.col_buffer + y * (c->t.pic_width_in_mbs + 1) + x), (uint8_t *)(c->row_cols + x),
		(end - x) * sizeof(Edge264MvcColMb), c->t.plane_size_Y >= STREAM_MIN_SIZE);
	c->row_cols_start = 0;
	c->col_base -= c->t.pic_width_in_mbs + 1;
}

// Copies the last lines of row y - 1 to the guard of row y.
static void copy_row_guard(Edge264MvcContext *c, int y, int lines) {
	size_t sY = c->t.stride[0], sC = c->t.stride[1];
	uint8_t *dst = c->row_samples[y & 1], *src = c->row_samples[~y & 1];
	memcpy(dst - lines * sY, src + (16 - lines) * sY, lines * sY);
	dst += c->row_samples_C;
	src += c->row_samples_C;
	memcpy(dst - lines * sC, src + (c->t.mb_height_C - lines) * sC, lines * sC);
}

// Deblocks the end of the slice before row y, and writes what is then final.
static void deblock_row_above(Edge264MvcContext *c, int currPic, int y) {
	int first = c->t.next_deblock_addr, end = y * c->t.pic_width_in_mbs;
	if (first >= end)
		return;
	c->t.next_deblock_addr = end;
	if (c->t.disable_deblocking_filter_idc != 1) {
		deblock_range(c, currPic, first, end);
		copy_row_guard(c, y, ROW_GUARD);
		write_row_samples(c, currPic, y - 1, y * 16 - 3, y * c->t.mb_height_C - (c->t.ChromaArrayType == 3 ? 3 : 1));
	}
}

/**
 * Called after the last macroblock of row mby.
 */
static noinline void end_row_samples(Edge264MvcContext *c, int currPic) {
	Edge264MvcMacroblock *m = c->_mb;
	int mbx = c->mbx, y = c->mby;
	deblock_row_above(c, currPic, y);
	c->_mb = m;
	c->mbx = mbx;
	c->mby = y;
	if (c->t.disable_deblocking_filter_idc == 1)
		write_row_samples(c, currPic, y, y * 16 + 16, (y + 1) * c->t.mb_height_C);
	write_row_cols(c, y, c->t.pic_width_in_mbs);
	#if STREAM_ROWS
		_mm_sfence(); // before publishing the lines
	#endif
	copy_row_guard(c, y + 1, 1);
}

/**
 * Called at the end of the slice, to write all its samples to the frame and
 * continue there. If the slice is damaged, its last rows are left to deblock.
 */
static noinline void close_row_samples(Edge264MvcContext *c, int currPic, int damaged) {
	int end = c->CurrMbAddr, width = c->t.pic_width_in_mbs, hC = c->t.mb_height_C;
	if (end > (int)c->t.first_mb_in_slice) {
		int y = (end - 1) / width, x = end - y * width; // last row, and its length
		if (x < width)
			write_row_cols(c, y, x);
		if (!damaged) {
			deblock_row_above(c, currPic, y);
			deblock_range(c, currPic, c->t.next_deblock_addr, end);
			c->t.next_deblock_addr = end;
		} else if (c->out_Y < y * 16 - 3) {
			write_row_samples(c, currPic, y - 1, y * 16, y * hC);
		}
		if (x == width && end == width * c->t.pic_height_in_mbs) {
			write_row_samples(c, currPic, y, y * 16 + 16, (y + 1) * hC);
		} else {
			// the macroblocks after the slice may be written by another thread, and
			// the last lines will be read soon by the next slice
			write_row_samples(c, currPic, y, y * 16, y * hC);
			uint8_t *pic = c->t.samples_buffers[currPic];
			size_t sY = c->t.stride[0], sC = c->t.stride[1];
			const uint8_t *luma = c->row_samples[y & 1], *chroma = luma + c->row_samples_C;
			for (int l = c->out_Y - y * 16; l < 16; l++)
				memcpy(pic + (y * 16 + l) * sY, luma + l * sY, x * c->t.mbw_Y);
			for (int l = c->out_C - y * hC; l < hC; l++) {
				uint8_t *dst = pic + c->t.plane_size_Y + (y * hC + l) * sC;
				memcpy(dst, chroma + l * sC, x * c->t.mbw_C);
				memcpy(dst + c->t.stride_Cr, chroma + l * sC + c->t.stride_Cr, x * c->t.mbw_C);
			}
		}
		#if STREAM_ROWS
			_mm_sfence();
		#endif
	}
	c->row_samples[0] = c->row_samples[1] = NULL;
	c->col_base = c->t.col_buffer;
}
