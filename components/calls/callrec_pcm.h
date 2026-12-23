/*
 * One side of a call, from the kernel's 48 kHz 16-bit samples to the format iOS's recorder asks for (inject_callrec.m):
 * 48, 24, 16, 12 or 8 kHz, 16-bit or float, the same samples in each channel. No iOS in here: workbench/callrec_pcm_test.c.
 */
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define PCM_TAPS_A_STEP 32                      /* the low pass: taps for each step of the rate */
#define PCM_STEP_MAX    6
#define PCM_TAPS_MAX    (PCM_TAPS_A_STEP * PCM_STEP_MAX)

struct callrec_pcm {
	uint32_t step, taps;                    /* 48000 / the rate wanted */
	uint32_t channels, bytes;               /* a sample's */
	bool is_float;
	float tap[PCM_TAPS_MAX], past[2 * PCM_TAPS_MAX];        /* past: twice, so that any window of it is in one piece */
	uint32_t at, until;
};

/* false: a format this cannot make (planar with more than one channel, another rate, 24 bits, big-endian ...) */
static bool
callrec_pcm_set(struct callrec_pcm *p, double rate, bool is_float, uint32_t bits, uint32_t channels, bool planar)
{
	double sum = 0;

	memset(p, 0, sizeof(*p));
	if (!(rate >= 8000 && rate <= 48000) || 48000 / (uint32_t)rate * rate != 48000 || channels == 0 || channels > 2 || (planar && channels > 1) ||
	    bits != (is_float ? 32u : 16u)) {
		return false;
	}
	p->step = 48000 / (uint32_t)rate;
	p->channels = channels;
	p->bytes = bits / 8;
	p->is_float = is_float;
	p->taps = p->step > 1 ? p->step * PCM_TAPS_A_STEP : 1;
	for (uint32_t i = 0; i < p->taps; i++) {
		/* a windowed sinc, down 6 dB at 0.45 of the new rate */
		double x = i - (p->taps - 1) / 2.0, f = 0.9 / p->step;
		double sinc = fabs(x) < 1e-9 ? f : sin(M_PI * f * x) / (M_PI * x);
		double window = p->taps == 1 ? 1 : 0.42 - 0.5 * cos(2 * M_PI * i / (p->taps - 1)) + 0.08 * cos(4 * M_PI * i / (p->taps - 1));

		p->tap[i] = (float)(sinc * window);
		sum += p->tap[i];
	}
	for (uint32_t i = 0; i < p->taps; i++) {
		p->tap[i] /= (float)sum;
	}
	p->until = p->step;
	return true;
}

/* one sample in; true when a frame came out (at to: channels * bytes) */
static bool
callrec_pcm_put(struct callrec_pcm *p, int16_t sample, void *to)
{
	float v = 0;

	p->past[p->at] = p->past[p->at + p->taps] = sample / 32768.0f;
	p->at = (p->at + 1) % p->taps;
	if (--p->until != 0) {
		return false;
	}
	p->until = p->step;
	for (uint32_t i = 0; i < p->taps; i++) {
		v += p->tap[i] * p->past[p->at + i];
	}
	for (uint32_t c = 0; c < p->channels; c++) {
		if (p->is_float) {
			memcpy((char *)to + c * 4, &v, 4);
		} else {
			float r = v * 32768.0f;
			int16_t s = (int16_t)lrintf(r > 32767 ? 32767 : r < -32768 ? -32768 : r);

			memcpy((char *)to + c * 2, &s, 2);
		}
	}
	return true;
}
