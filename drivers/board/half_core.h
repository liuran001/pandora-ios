/*
 * The arithmetic of a half-float frame ('RGhA', what CoreAnimation draws on a display with more than sRGB to show), apart from
 * any hardware: the numbers of the display's own colour block for such a frame (board/backlight.c dd_show()), and the same done
 * by the CPU for the frames the display does not read itself (iokit/MiniIOMobileFramebuffer.cpp). Integers only, nothing of the
 * kernel's: workbench/half_test.c compiles the same file. (2026-12-22)
 *
 * What such a frame holds (iOS 27's QuartzCore, compositing_color_space() = sRGB): red, green, blue and alpha as four 16-bit
 * floats, gamma-encoded as sRGB, in sRGB's primaries, going on below 0 and above 1: a colour of Display P3 that sRGB does not
 * have has a negative number in it, light brighter than white one above 1 (as far as the display's headroom).
 *
 * What is done with it: made linear, multiplied by a 3x3 matrix, held to 0 .. 1, encoded again. The matrix takes sRGB's
 * primaries to the panel's (taken for Display P3) and holds the EDR factor, 1 / headroom: white comes out at the factor, the
 * brightest light there is at 1, the panel's full. Without EDR the factor is 1.
 */
#ifndef _HAKIOS_HALF_CORE_H
#define _HAKIOS_HALF_CORE_H

#include <stdint.h>
#include <stdbool.h>

#define HALF_Q                  24              /* fraction bits of the numbers here */
#define HALF_ONE                (1ll << HALF_Q)
#define HALF_FACTOR_ONE         0x10000u        /* iOS's EDR factor: 16 fraction bits */
#define HALF_FACTOR_LEAST       (HALF_FACTOR_ONE / 16)

/* what is made of the colours (boot-arg hdr_csc) */
enum half_kind {
	HALF_RAW,                       /* nothing: the frame's encoded numbers as they are (no EDR) */
	HALF_P3,                        /* sRGB's primaries to Display P3's */
	HALF_SRGB,                      /* linear and back, no other primaries: the panel gets sRGB's numbers, as from an 8-bit frame */
	HALF_KINDS
};

/* linear sRGB to linear Display P3 (both D65; from the primaries' chromaticities), row by row, 24 fraction bits */
static const int32_t half_srgb_to_p3[9] = {
	13798622, 2978594, 0,
	556906, 16220310, 0,
	286599, 1214627, 15275990,
};

/* what of linear sRGB the colours of Display P3 reach, 24 fraction bits: 0.0 to 1.0 P3 is from here to 1 minus this */
static const int32_t half_p3_below[3] = { 3773870, 705599, 1648757 };

/* a number of 24 fraction bits as a 16-bit float, the nearest */
static inline uint16_t
half_from_q24(int64_t v)
{
	uint16_t sign = v < 0 ? 0x8000 : 0;
	uint64_t a = v < 0 ? -(uint64_t)v : (uint64_t)v;
	unsigned top;

	if (a < 1024) {
		return (uint16_t)(sign | a);            /* (a float too small for an exponent counts in 2^-24) */
	}
	top = 63 - (unsigned)__builtin_clzll(a);
	if (top > 10) {
		a = (a + (1ull << (top - 11))) >> (top - 10);   /* 1024 .. 2048 */
	}
	/* (rounded up to 2048: the exponent one higher, the mantissa 0 -- the addition does it) */
	a += (uint64_t)(top - 10) << 10;
	return (uint16_t)(sign | (a > 0x7bff ? 0x7bff : a));
}

/* ... and back; more than the largest and what is no number: the largest */
static inline int64_t
half_to_q24(uint16_t h)
{
	unsigned e = h >> 10 & 31, m = h & 1023;
	int64_t a = e == 0 ? m : e == 31 ? 2047ll << 29 : (int64_t)(1024 + m) << (e - 1);

	return h & 0x8000 ? -a : a;
}

/* iOS's factor, or 1 for one that cannot be meant */
static inline uint32_t
half_factor(uint64_t factor)
{
	return factor >= HALF_FACTOR_LEAST && factor <= HALF_FACTOR_ONE ? (uint32_t)factor : HALF_FACTOR_ONE;
}

/* the matrix, the factor in it, 24 fraction bits */
static inline void
half_matrix(enum half_kind kind, uint32_t factor, int32_t out[9])
{
	for (unsigned i = 0; i < 9; i++) {
		int64_t v = kind == HALF_P3 ? half_srgb_to_p3[i] : i % 4 == 0 ? HALF_ONE : 0;

		out[i] = (int32_t)((v * factor + HALF_FACTOR_ONE / 2) >> 16);
	}
}

/*
 * The colour block of a VIG pipe for half floats (Qualcomm's "FP16" UNMULT / IGC / CSC / GC, version 1): one word of what is on,
 * then ten of two floats each, the first in the low half: three rows of red's, green's, blue's share and an offset; the least and
 * the most of red, green and blue before the matrix; the least and the most after it. The registers and their bits: Linux
 * dpu_hw_sspp_v13.c, Qualcomm's sde_hw_color_proc_v4.c. The order of the numbers: Qualcomm's display library's own table for
 * sRGB to P3 (sde-drm/drm_plane.cpp csc_fp16_convert), whose numbers half_test.c compares these with.
 */
#define HALF_CONFIG_IGC         (1u << 1)       /* sRGB's encoding undone */
#define HALF_CONFIG_CSC         (1u << 2)
#define HALF_CONFIG_GC          (1u << 4)       /* encoded again, as sRGB (bit 5: as PQ) */
#define HALF_CONFIG_ALL         0x3fu
#define HALF_WORDS              10

struct half_block {
	uint32_t config;
	uint32_t word[HALF_WORDS];
};

static inline uint32_t
half_pair(int64_t low, int64_t high)
{
	return half_from_q24(low) | (uint32_t)half_from_q24(high) << 16;
}

static inline void
half_block(enum half_kind kind, uint32_t factor, struct half_block *out)
{
	int32_t m[9];

	half_matrix(kind, factor, m);
	out->config = kind == HALF_RAW ? 0 : HALF_CONFIG_IGC | HALF_CONFIG_CSC | HALF_CONFIG_GC;
	for (unsigned row = 0; row < 3; row++) {
		out->word[2 * row] = half_pair(m[3 * row], m[3 * row + 1]);
		out->word[2 * row + 1] = half_pair(m[3 * row + 2], 0);
	}
	for (unsigned i = 0; i < 3; i++) {
		/* (all of the headroom goes through: the factor brings it to 1) */
		int64_t below = -((int64_t)half_p3_below[i] * HALF_FACTOR_ONE / factor);
		int64_t above = (HALF_ONE + half_p3_below[i]) * HALF_FACTOR_ONE / factor;

		out->word[6 + i] = half_pair(below, above);
	}
	out->word[9] = half_pair(0, HALF_ONE);
}

/* ---- the same by the CPU ---- */

#define HALF_LINEAR_Q           14
#define HALF_LINEAR_ONE         (1 << HALF_LINEAR_Q)
#define HALF_LINEAR_MOST        (16 << HALF_LINEAR_Q)
#define HALF_FLOATS             0x7c00          /* the floats from 0 up, infinity not among them */

struct half_tables {
	int32_t linear[HALF_FLOATS];            /* an encoded float from 0 up, made linear */
	uint8_t encoded[HALF_LINEAR_ONE + 1];   /* linear 0 .. 1 as an encoded byte */
};

/* an encoded sRGB value from 0 up, made linear; 24 fraction bits both; no more than 16 comes out */
static inline int64_t
half_decode(int64_t v)
{
	uint64_t x, x2, low = 0, high = 4ull << 28;

	if (v <= 678640) {                              /* 0.04045 */
		return v * 25 / 323;                    /* / 12.92 */
	}
	if (v >= 55271134) {                            /* 3.2944, 16 of linear light */
		return 16 * HALF_ONE;
	}
	/* ((v + 0.055) / 1.055) ^ 2.4 = x^2 * z, z^5 = x^2, 28 fraction bits */
	x = ((uint64_t)v * 16 * 1000 + 14763950080ull) / 1055;
	x2 = x * x >> 28;
	while (low < high) {
		uint64_t z = (low + high + 1) / 2, z2 = z * z >> 28, z4 = z2 * z2 >> 28;

		if ((z4 * z >> 28) <= x2) {
			low = z;
		} else {
			high = z - 1;
		}
	}
	return (int64_t)((x2 * low >> 28) + 8) >> 4;
}

static inline void
half_tables_make(struct half_tables *t)
{
	unsigned at = 0;

	for (unsigned h = 0; h < HALF_FLOATS; h++) {
		t->linear[h] = (int32_t)((half_decode(half_to_q24((uint16_t)h)) + (1 << (HALF_Q - HALF_LINEAR_Q - 1))) >> (HALF_Q - HALF_LINEAR_Q));
	}
	for (unsigned byte = 0; byte < 256; byte++) {
		/* the last linear value this byte is the nearest to */
		int64_t end = half_decode((2 * (int64_t)byte + 1) * HALF_ONE / 510) >> (HALF_Q - HALF_LINEAR_Q);

		for (; at <= HALF_LINEAR_ONE && (byte == 255 || at <= end); at++) {
			t->encoded[at] = (uint8_t)byte;
		}
	}
}

static inline int64_t
half_linear(const struct half_tables *t, uint16_t h)
{
	unsigned a = h & 0x7fff;
	int64_t v = a < HALF_FLOATS ? t->linear[a] : a == HALF_FLOATS ? HALF_LINEAR_MOST : 0;   /* (no number: 0) */

	return h & 0x8000 ? -v : v;
}

static inline uint32_t
half_byte(const struct half_tables *t, const int32_t row[3], int64_t r, int64_t g, int64_t b)
{
	int64_t v = (row[0] * r + row[1] * g + row[2] * b) >> HALF_Q;

	return t->encoded[v < 0 ? 0 : v > HALF_LINEAR_ONE ? HALF_LINEAR_ONE : v];
}

/* N pixels of four half floats (red, green, blue, alpha) as 32-bit BGRA, by the matrix */
static inline void
half_row(const struct half_tables *t, const int32_t matrix[9], const uint16_t *from, uint32_t *to, unsigned n)
{
	uint64_t last = 0;
	uint32_t made = 0;

	for (unsigned i = 0; i < n; i++, from += 4) {
		uint64_t pixel = from[0] | (uint64_t)from[1] << 16 | (uint64_t)from[2] << 32 | (uint64_t)from[3] << 48;

		/* (a picture of a user interface: the pixel beside is the same more often than not) */
		if (i == 0 || pixel != last) {
			int64_t r = half_linear(t, from[0]), g = half_linear(t, from[1]), b = half_linear(t, from[2]);
			int64_t a = from[3] == 0x3c00 ? HALF_ONE : half_to_q24(from[3]);

			a = a < 0 ? 0 : a > HALF_ONE ? HALF_ONE : a;
			made = half_byte(t, matrix + 6, r, g, b) | half_byte(t, matrix + 3, r, g, b) << 8 |
			    half_byte(t, matrix, r, g, b) << 16 | (uint32_t)((a * 255 + HALF_ONE / 2) >> HALF_Q) << 24;
			last = pixel;
		}
		to[i] = made;
	}
}

#endif /* _HAKIOS_HALF_CORE_H */
