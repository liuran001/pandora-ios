/*
 * Display-space layer composition for MiniIOMobileFramebuffer (boot-arg fb_comp=1), apart from any
 * kernel or hardware interfaces: blends a two-layer frame (BGRA + BGRA, or two-plane 420f/420v
 * YCbCr + BGRA) at the display's own resolution into a cached buffer that the display controller
 * then scans out and scales to the panel itself (hakios_dd_show()).
 *
 * Plain C11/C++ integers and optional ARM64 NEON, nothing of the kernel's: workbench/backlight_driver_test.c
 * compiles and tests this same header on the host (with ASan/UBSan) and on aarch64.
 */
#ifndef _HAKIOS_COMP_CORE_H
#define _HAKIOS_COMP_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

struct comp_stats {
	uint64_t px_opaque;             /* top alpha == 255 (or outside bottom rect): copied from top without reading bottom */
	uint64_t px_transparent;        /* top == 0: copied from bottom without blending */
	uint64_t px_blended;            /* translucent top: alpha-blended over bottom */
};

/*
 * Premultiplied pixel `s` over `d`: bit-identical to MiniIOMobileFramebuffer.cpp's over() and over4().
 * Only s == 0x00000000 leaves `d` untouched (an additive premultiplied pixel with alpha 0 and non-zero
 * RGB still runs the formula, matching over()).
 */
static inline uint32_t
comp_over_pixel(uint32_t s, uint32_t d)
{
	uint32_t a = s >> 24, k = 255u - a;

	if (a == 255u) {
		return s;
	}
	if (s == 0u) {
		return d;
	}
	uint32_t rb = (s & 0x00ff00ffu) + ((((d & 0x00ff00ffu) * k + 0x00800080u) >> 8) & 0x00ff00ffu);
	uint32_t ga = ((s >> 8) & 0x00ff00ffu) + (((((d >> 8) & 0x00ff00ffu) * k + 0x00800080u) >> 8) & 0x00ff00ffu);

	return (rb & 0x00ff00ffu) | ((ga & 0x00ff00ffu) << 8);
}

#if defined(__ARM_NEON) || defined(__aarch64__)
static inline uint32x4_t
comp_over4_neon(uint32x4_t s32, uint32x4_t d32)
{
	static const uint8_t alphas[16] = { 3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15 };
	uint8x16_t s = vreinterpretq_u8_u32(s32);
	uint8x16_t d = vreinterpretq_u8_u32(d32);
	uint8x16_t k = vmvnq_u8(vqtbl1q_u8(s, vld1q_u8(alphas)));
	uint16x8_t half = vdupq_n_u16(128);
	uint16x8_t lo = vmlal_u8(half, vget_low_u8(d), vget_low_u8(k));
	uint16x8_t hi = vmlal_high_u8(half, d, k);
	uint8x16_t sum = vaddq_u8(s, vshrn_high_n_u16(vshrn_n_u16(lo, 8), hi, 8));

	return vreinterpretq_u32_u8(vbslq_u8(vreinterpretq_u8_u32(vceqzq_u32(s32)), d, sum));
}
#endif

/*
 * Composite `count` pixels of premultiplied BGRA `top` over `bot` into `out`.
 * Four pixels at a time:
 *   - all top == 0: copy `bot` directly (zero blend arithmetic);
 *   - all top alpha == 255: copy `top` directly WITHOUT reading `bot` from memory;
 *   - mixed: exact over() / NEON over4().
 * `st` may be NULL.
 */
static inline void
comp_blend_row(uint32_t *out, const uint32_t *bot, const uint32_t *top, uint32_t count, bool use_neon,
    struct comp_stats *st)
{
	uint64_t opaque = 0, trans = 0, blended = 0;
	uint32_t i = 0;

#if defined(__ARM_NEON) || defined(__aarch64__)
	if (use_neon) {
		for (; i + 4u <= count; i += 4u) {
			uint32x4_t ts = vld1q_u32(top + i);

			if (vmaxvq_u32(ts) == 0u) {
				vst1q_u32(out + i, vld1q_u32(bot + i));
				trans += 4u;
			} else if (vminvq_u32(ts) >= 0xff000000u) {
				vst1q_u32(out + i, ts);
				opaque += 4u;
			} else {
				uint32x4_t ds = vld1q_u32(bot + i);

				vst1q_u32(out + i, comp_over4_neon(ts, ds));
				blended += 4u;
			}
		}
	}
#else
	(void)use_neon;
#endif
	for (; i + 4u <= count; i += 4u) {
		uint32_t s0 = top[i], s1 = top[i + 1u], s2 = top[i + 2u], s3 = top[i + 3u];

		if ((s0 | s1 | s2 | s3) == 0u) {
			out[i] = bot[i];
			out[i + 1u] = bot[i + 1u];
			out[i + 2u] = bot[i + 2u];
			out[i + 3u] = bot[i + 3u];
			trans += 4u;
		} else if ((s0 & s1 & s2 & s3) >= 0xff000000u) {
			out[i] = s0;
			out[i + 1u] = s1;
			out[i + 2u] = s2;
			out[i + 3u] = s3;
			opaque += 4u;
		} else {
			for (uint32_t j = 0; j < 4u; j++) {
				uint32_t s = top[i + j];

				if (s == 0u) {
					out[i + j] = bot[i + j];
					trans++;
				} else if (s >= 0xff000000u) {
					out[i + j] = s;
					opaque++;
				} else {
					out[i + j] = comp_over_pixel(s, bot[i + j]);
					blended++;
				}
			}
		}
	}
	for (; i < count; i++) {
		uint32_t s = top[i];

		if (s == 0u) {
			out[i] = bot[i];
			trans++;
		} else if (s >= 0xff000000u) {
			out[i] = s;
			opaque++;
		} else {
			out[i] = comp_over_pixel(s, bot[i]);
			blended++;
		}
	}
	if (st != NULL) {
		st->px_opaque += opaque;
		st->px_transparent += trans;
		st->px_blended += blended;
	}
}

/*
 * One display row of width `width`: full-screen `top` over a bottom layer occupying columns
 * [bot_x0, bot_x1) on this row (`bot_row` points to pixel 0 of that span; NULL if this row is
 * outside the bottom layer's vertical span). Outside the bottom span, over(s, 0) == s identically.
 */
static inline void
comp_blend_row_bot_subrect(uint32_t *out, const uint32_t *bot_row, uint32_t bot_x0, uint32_t bot_x1,
    const uint32_t *top, uint32_t width, bool use_neon, struct comp_stats *st)
{
	if (bot_row == NULL || bot_x0 >= bot_x1 || bot_x0 >= width) {
		memcpy(out, top, (size_t)width * 4u);
		if (st != NULL) {
			st->px_opaque += width;
		}
		return;
	}
	if (bot_x1 > width) {
		bot_x1 = width;
	}
	if (bot_x0 > 0u) {
		memcpy(out, top, (size_t)bot_x0 * 4u);
		if (st != NULL) {
			st->px_opaque += bot_x0;
		}
	}
	comp_blend_row(out + bot_x0, bot_row, top + bot_x0, bot_x1 - bot_x0, use_neon, st);
	if (bot_x1 < width) {
		uint32_t right = width - bot_x1;

		memcpy(out + bot_x1, top + bot_x1, (size_t)right * 4u);
		if (st != NULL) {
			st->px_opaque += right;
		}
	}
}

/*
 * One display row of width `width`: a top sub-rect occupying columns [top_x0, top_x1) (`top_row`
 * points to pixel 0 of that span; NULL if this row is outside the top layer's vertical span) over
 * a full-screen `bot`.
 */
static inline void
comp_blend_row_top_subrect(uint32_t *out, const uint32_t *bot, const uint32_t *top_row, uint32_t top_x0,
    uint32_t top_x1, uint32_t width, bool use_neon, struct comp_stats *st)
{
	if (top_row == NULL || top_x0 >= top_x1 || top_x0 >= width) {
		memcpy(out, bot, (size_t)width * 4u);
		if (st != NULL) {
			st->px_transparent += width;
		}
		return;
	}
	if (top_x1 > width) {
		top_x1 = width;
	}
	if (top_x0 > 0u) {
		memcpy(out, bot, (size_t)top_x0 * 4u);
		if (st != NULL) {
			st->px_transparent += top_x0;
		}
	}
	comp_blend_row(out + top_x0, bot + top_x0, top_row, top_x1 - top_x0, use_neon, st);
	if (top_x1 < width) {
		uint32_t right = width - top_x1;

		memcpy(out + top_x1, bot + top_x1, (size_t)right * 4u);
		if (st != NULL) {
			st->px_transparent += right;
		}
	}
}

/* ---- Two-plane YCbCr ('420f' / '420v') + BGRA in display space ---- */

struct comp_yuv_tables {
	int32_t cr_r[256];
	int32_t cb_g[256];
	int32_t cr_g[256];
	int32_t cb_b[256];
	int32_t luma[256];
};

/* BT.601 full-range ('420f', video=false) or video-range ('420v', video=true), matching drawYUV(). */
static inline void
comp_yuv_init(struct comp_yuv_tables *t, bool video)
{
	for (int32_t i = 0; i < 256; i++) {
		int32_t c = i - 128;

		if (video) {
			c = c * 255 / 224;
		}
		t->cr_r[i] = (359 * c) >> 8;
		t->cb_g[i] = 88 * c;
		t->cr_g[i] = 183 * c;
		t->cb_b[i] = (454 * c) >> 8;
		t->luma[i] = video ? ((i - 16) * 298) >> 8 : i;
	}
}

static inline uint32_t
comp_yuv_pixel(const struct comp_yuv_tables *t, const uint8_t *yl, const uint8_t *cl, uint32_t col_entry)
{
	const uint8_t *c = cl + (col_entry >> 16);
	const int32_t yv = t->luma[yl[col_entry & 0xffffu]];
	int32_t r = yv + t->cr_r[c[1]];
	int32_t g = yv - ((t->cb_g[c[0]] + t->cr_g[c[1]]) >> 8);
	int32_t b = yv + t->cb_b[c[0]];

	r = r < 0 ? 0 : r > 255 ? 255 : r;
	g = g < 0 ? 0 : g > 255 ? 255 : g;
	b = b < 0 ? 0 : b > 255 ? 255 : b;
	return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

/*
 * One display row of width `width`: a two-plane YCbCr layer occupying [yuv_x0, yuv_x1) under an
 * optional full-screen BGRA `top` (NULL if standalone YUV).
 * `col_map[x]` holds `luma_x | (chroma_byte_offset << 16)` for x in [yuv_x0, yuv_x1).
 * `yl` / `cl` are NULL if this row is outside the YUV vertical span.
 * Where `top` is opaque (alpha == 255), YUV conversion and memory reads are skipped completely.
 */
static inline void
comp_blend_yuv_row(uint32_t *out, const struct comp_yuv_tables *t, const uint8_t *yl, const uint8_t *cl,
    const uint32_t *col_map, uint32_t yuv_x0, uint32_t yuv_x1, const uint32_t *top, uint32_t width,
    struct comp_stats *st)
{
	uint64_t opaque = 0, trans = 0, blended = 0;

	if (yl == NULL || cl == NULL || yuv_x0 >= yuv_x1 || yuv_x0 >= width) {
		if (top != NULL) {
			memcpy(out, top, (size_t)width * 4u);
			opaque += width;
		} else {
			for (uint32_t x = 0; x < width; x++) {
				out[x] = 0xff000000u;
			}
		}
		if (st != NULL) {
			st->px_opaque += opaque;
		}
		return;
	}
	if (yuv_x1 > width) {
		yuv_x1 = width;
	}
	if (yuv_x0 > 0u) {
		if (top != NULL) {
			memcpy(out, top, (size_t)yuv_x0 * 4u);
			opaque += yuv_x0;
		} else {
			for (uint32_t x = 0; x < yuv_x0; x++) {
				out[x] = 0xff000000u;
			}
		}
	}
	if (top == NULL) {
		for (uint32_t x = yuv_x0; x < yuv_x1; x++) {
			out[x] = comp_yuv_pixel(t, yl, cl, col_map[x]);
		}
		trans += yuv_x1 - yuv_x0;
	} else {
		for (uint32_t x = yuv_x0; x < yuv_x1; x++) {
			uint32_t s = top[x];

			if (s >= 0xff000000u) {
				out[x] = s;
				opaque++;
			} else {
				uint32_t d = comp_yuv_pixel(t, yl, cl, col_map[x]);

				if (s == 0u) {
					out[x] = d;
					trans++;
				} else {
					out[x] = comp_over_pixel(s, d);
					blended++;
				}
			}
		}
	}
	if (yuv_x1 < width) {
		uint32_t right = width - yuv_x1;

		if (top != NULL) {
			memcpy(out + yuv_x1, top + yuv_x1, (size_t)right * 4u);
			opaque += right;
		} else {
			for (uint32_t x = yuv_x1; x < width; x++) {
				out[x] = 0xff000000u;
			}
		}
	}
	if (st != NULL) {
		st->px_opaque += opaque;
		st->px_transparent += trans;
		st->px_blended += blended;
	}
}

#endif /* _HAKIOS_COMP_CORE_H */
