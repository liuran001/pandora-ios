/* components/calls/callrec_pcm.h: a call's samples in the formats iOS's recorder may ask for */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include "../components/calls/callrec_pcm.h"

#define CHECK(x, ...)   do { if (!(x)) { printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #x); printf(__VA_ARGS__); puts(""); exit(1); } } while (0)

/* the level a tone of f Hz comes out with, a second of it, in dB of what went in */
static double
through(struct callrec_pcm *p, double rate, double f, unsigned *frames)
{
	double sum = 0;
	unsigned n = 0, counted = 0;

	for (unsigned i = 0; i < 48000; i++) {
		char out[8];
		float v;
		int16_t s;

		if (!callrec_pcm_put(p, (int16_t)lrint(16384 * sin(2 * M_PI * f * i / 48000)), out)) {
			continue;
		}
		memcpy(&v, out, 4);
		memcpy(&s, out, 2);
		if (!p->is_float) {
			v = s / 32768.0f;
		}
		if (++n > rate / 10) {
			sum += v * v;
			counted++;
		}
		CHECK(p->channels == 1 || memcmp(out, out + p->bytes, p->bytes) == 0, "the channels differ");
	}
	*frames = n;
	return 10 * log10(sum / counted / 0.125 + 1e-12);
}

int
main(void)
{
	static const double rates[] = { 48000, 24000, 16000, 12000, 8000 };
	struct callrec_pcm p;
	unsigned n;

	for (unsigned r = 0; r < 5; r++) {
		for (unsigned k = 0; k < 4; k++) {
			double db;

			CHECK(callrec_pcm_set(&p, rates[r], k & 1, k & 1 ? 32 : 16, 1 + k / 2, false), "%g Hz refused", rates[r]);
			db = through(&p, rates[r], 1000, &n);
			CHECK(n == (unsigned)rates[r], "%u frames a second at %g Hz", n, rates[r]);
			CHECK(fabs(db) < 0.1, "1 kHz at %g Hz: %.2f dB", rates[r], db);
			if (r > 0) {
				CHECK(callrec_pcm_set(&p, rates[r], k & 1, k & 1 ? 32 : 16, 1, false), "again");
				db = through(&p, rates[r], rates[r] * 0.6, &n);
				CHECK(db < -50, "%g Hz folds back at %g Hz: %.1f dB", rates[r] * 0.6, rates[r], db);
			}
		}
	}
	/* full scale stays inside 16 bits, and at 48 kHz every sample is itself */
	CHECK(callrec_pcm_set(&p, 48000, false, 16, 1, true), "planar mono");
	for (int s = -32768; s < 32768; s++) {
		int16_t out;

		CHECK(callrec_pcm_put(&p, (int16_t)s, &out) && out == s, "%d comes out %d", s, out);
	}
	CHECK(!callrec_pcm_set(&p, 44100, true, 32, 1, false) && !callrec_pcm_set(&p, 0, true, 32, 1, false) &&
	    !callrec_pcm_set(&p, 96000, true, 32, 1, false) && !callrec_pcm_set(&p, 48000, true, 32, 2, true) &&
	    !callrec_pcm_set(&p, 48000, false, 24, 1, false) && !callrec_pcm_set(&p, 48000, true, 32, 0, false) &&
	    !callrec_pcm_set(&p, NAN, true, 32, 1, false), "a format it cannot make is taken");
	puts("callrec_pcm: ok");
	return 0;
}
