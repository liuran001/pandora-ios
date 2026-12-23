/* A half-float frame's colours (drivers/board/half_core.h): the display's colour block for it, and the CPU's way, against floating point. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board/half_core.h"

static int checks, failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static double
value(uint16_t h)
{
	double a = (h >> 10 & 31) == 0 ? ldexp(h & 1023, -24) : ldexp(1024 + (h & 1023), (h >> 10 & 31) - 25);

	return h & 0x8000 ? -a : a;
}

static double
decode(double v)
{
	double a = fabs(v), l = a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4);

	return v < 0 ? -l : l;
}

static double
encode(double l)
{
	return l <= 0.0031308 ? 12.92 * l : 1.055 * pow(l, 1 / 2.4) - 0.055;
}

static double
clamp(double v)
{
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

/* what the display's colour block makes of a pixel, by the words it is given (the order: half_core.h) */
static void
display(const struct half_block *b, const double in[3], double out[3])
{
	double l[3];

	for (int i = 0; i < 3; i++) {
		l[i] = decode(in[i]);
		l[i] = fmin(fmax(l[i], value((uint16_t)b->word[6 + i])), value((uint16_t)(b->word[6 + i] >> 16)));
	}
	for (int i = 0; i < 3; i++) {
		double v = value((uint16_t)b->word[2 * i]) * l[0] + value((uint16_t)(b->word[2 * i] >> 16)) * l[1] +
		    value((uint16_t)b->word[2 * i + 1]) * l[2] + value((uint16_t)(b->word[2 * i + 1] >> 16));

		out[i] = encode(fmin(fmax(v, value((uint16_t)b->word[9])), value((uint16_t)(b->word[9] >> 16))));
	}
}

int
main(void)
{
	/* Qualcomm's own numbers for sRGB to P3 (display library, sde-drm/drm_plane.cpp csc_fp16_convert[kFP16CscSrgb2Dcip3]) */
	static const uint16_t theirs[20] = { 0x3a94, 0x31ae, 0, 0, 0x2840, 0x3bbc, 0, 0, 0x2460, 0x2ca2, 0x3b49, 0,
		                             0xb333, 0x3ce6, 0xa962, 0x3c2b, 0xae49, 0x3c65, 0, 0x3c00 };
	static struct half_tables tables;
	struct half_block block;
	int32_t matrix[9];

	for (unsigned h = 0; h < 0x7c00; h++) {
		CHECK(half_from_q24(half_to_q24((uint16_t)h)) == h, "%#x and back: %#x", h, half_from_q24(half_to_q24((uint16_t)h)));
		CHECK(ldexp((double)half_to_q24((uint16_t)h), -24) == value((uint16_t)h), "%#x", h);
	}
	CHECK(half_from_q24(HALF_ONE) == 0x3c00 && half_from_q24(-HALF_ONE) == 0xbc00 && half_from_q24(0) == 0, "one");
	for (int i = 0; i < 100000; i++) {
		int64_t v = (int64_t)(((double)rand() / RAND_MAX - 0.5) * 8 * HALF_ONE);
		double is = value(half_from_q24(v)), want = ldexp((double)v, -24);

		CHECK(fabs(is - want) <= fabs(want) / 2048 + ldexp(1, -25), "%f: %f", want, is);
	}

	/* the block's words: theirs, but for the last bits of their rounding */
	half_block(HALF_P3, HALF_FACTOR_ONE, &block);
	CHECK(block.config == 0x16, "IGC, CSC, GC: %#x", block.config);
	for (int i = 0; i < 20; i++) {
		uint16_t ours = (uint16_t)(block.word[i / 2] >> (i & 1 ? 16 : 0));

		CHECK(abs((int)ours - (int)theirs[i]) <= 1, "number %d: %#x, theirs %#x", i, ours, theirs[i]);
	}
	half_block(HALF_RAW, HALF_FACTOR_ONE, &block);
	CHECK(block.config == 0, "raw: nothing on");

	half_tables_make(&tables);
	for (unsigned h = 0; h < 0x4000; h++) {
		double want = fmin(decode(value((uint16_t)h)), 16);

		CHECK(fabs(tables.linear[h] / 16384.0 - want) <= 0.6 / 16384 + want * 1e-5, "%#x: %f, %f wanted", h, tables.linear[h] / 16384.0, want);
	}

	/* pixels, by the display's words and by the CPU, at three factors */
	for (int f = 0; f < 3; f++) {
		uint32_t factor = HALF_FACTOR_ONE >> f;
		double headroom = 1 << f;

		for (int kind = HALF_P3; kind <= HALF_SRGB; kind++) {
			half_block(kind, factor, &block);
			half_matrix(kind, factor, matrix);
			for (int i = 0; i < 60000; i++) {
				uint16_t pixel[4];
				double in[3], want[3];
				uint32_t is;

				for (int k = 0; k < 3; k++) {
					/* (every other one within plain sRGB, a grey now and then) */
					double v = i & 1 ? (double)rand() / RAND_MAX : ((double)rand() / RAND_MAX) * (encode(headroom) + 0.3) - 0.3;

					pixel[k] = i % 7 == 0 && k ? pixel[0] : half_from_q24((int64_t)(v * HALF_ONE));
					in[k] = value(pixel[k]);
				}
				pixel[3] = 0x3c00;
				display(&block, in, want);
				half_row(&tables, matrix, pixel, &is, 1);
				CHECK(is >> 24 == 255, "opaque");
				for (int k = 0; k < 3; k++) {
					int got = is >> (16 - 8 * k) & 255;

					/* (a negative number is held at the panel's gamut by the display before the matrix, by the CPU after it) */
					if (in[0] >= 0 && in[1] >= 0 && in[2] >= 0 && in[0] <= encode(headroom) && in[1] <= encode(headroom) &&
					    in[2] <= encode(headroom)) {
						CHECK(fabs(got - want[k] * 255) <= 1.2, "%f %f %f, factor 1/%g, colour %d: %d, %f wanted", in[0], in[1], in[2],
						    headroom, k, got, want[k] * 255);
					}
				}
				if (i % 7 == 0 && in[0] >= 0) {
					double grey = clamp(encode(fmin(decode(in[0]), headroom) / headroom));

					CHECK(fabs(want[0] - grey) < 0.003 && fabs(want[1] - grey) < 0.003 && fabs(want[2] - grey) < 0.003,
					    "a grey stays one: %f: %f %f %f", grey, want[0], want[1], want[2]);
				}
			}
		}
	}

	/* the primaries of Display P3, as CoreAnimation writes them (extended sRGB): each comes out as itself alone */
	{
		static const double p3[3][3] = { { 1.0931, -0.2267, -0.1501 }, { -0.5116, 1.0183, -0.3107 }, { 0, 0, 1.0420 } };

		half_block(HALF_P3, HALF_FACTOR_ONE, &block);
		half_matrix(HALF_P3, HALF_FACTOR_ONE, matrix);
		for (int c = 0; c < 3; c++) {
			double out[3];
			uint16_t pixel[4] = { half_from_q24((int64_t)(p3[c][0] * HALF_ONE)), half_from_q24((int64_t)(p3[c][1] * HALF_ONE)),
				              half_from_q24((int64_t)(p3[c][2] * HALF_ONE)), 0x3c00 };
			uint32_t is;

			display(&block, p3[c], out);
			half_row(&tables, matrix, pixel, &is, 1);
			for (int k = 0; k < 3; k++) {
				CHECK(fabs(out[k] - (k == c)) < 0.035, "P3's primary %d, colour %d: %f", c, k, out[k]);
				CHECK(abs((int)(is >> (16 - 8 * k) & 255) - (k == c ? 255 : 0)) < 9, "P3's primary %d by the CPU: %#x", c, is);
			}
		}
	}

	/* what cannot be a colour */
	{
		const uint16_t odd[4 * 4] = { 0x7e00, 0xfe00, 0x7c00, 0x3c00, 0xfc00, 0x7bff, 0xfbff, 0xffff, 0, 0, 0, 0, 0x3c00, 0x3c00, 0x3c00, 0x3800 };
		uint32_t out[4];

		half_matrix(HALF_SRGB, HALF_FACTOR_ONE, matrix);
		half_row(&tables, matrix, odd, out, 4);
		CHECK(out[0] == 0xff0000ff && (out[1] & 0xffffff) == 0x00ff00 && out[2] == 0 && out[3] == 0x80ffffff, "%x %x %x %x", out[0], out[1],
		    out[2], out[3]);
	}
	CHECK(half_factor(0) == HALF_FACTOR_ONE && half_factor(0x8000) == 0x8000 && half_factor(1) == HALF_FACTOR_ONE &&
	    half_factor(0x20000) == HALF_FACTOR_ONE, "factors");

	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}
