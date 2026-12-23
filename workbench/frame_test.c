/* When a picture was shown, as told to CoreAnimation (drivers/board/frame_core.h): a modelled panel, its counter, late looks at it. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board/frame_core.h"

static int checks, failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; if (failures < 40) { printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } } while (0)

/* the panel: a tick every PERIOD, a frame begun START counts of VSYNC clocks after it */
#define INIT    2622u
#define START   2650u
#define VSYNC   61u

struct panel {
	uint64_t hz, first;
	double period;                  /* absolute time units */
};

static uint64_t
from_tick(const struct panel *p)
{
	return (uint64_t)(START - INIT) * VSYNC * p->hz / FRAME_XO_HZ;
}

static uint64_t
tick(const struct panel *p, uint64_t n)
{
	return p->first + (uint64_t)((double)n * p->period);
}

static void
counter(const struct panel *p, uint64_t at, struct frame_reading *r)
{
	uint64_t n = (uint64_t)((double)(at - p->first) / p->period);

	while (tick(p, n) > at) {
		n--;
	}
	while (tick(p, n + 1) <= at) {
		n++;
	}
	r->at = at;
	r->vsync = VSYNC | 1u << 20;            /* (the tick connected: not part of the number) */
	r->init = INIT | 0x70000;
	r->start = START;
	r->count = (uint32_t)(INIT + (at - tick(p, n)) * FRAME_XO_HZ / p->hz / VSYNC);
}

static double
us(const struct panel *p, double t)
{
	return t * 1e6 / (double)p->hz;
}

static void
steady(uint64_t hz, double rate, bool broken)
{
	struct panel p = { hz, hz * 100, (double)hz / rate };
	struct frame_clock c;
	uint64_t last = 0;
	double worst = 0, jitter = 0;
	unsigned exact_frames = 0;

	frame_clock_init(&c, hz, 120, FRAME_LEAD_US);
	srand(1);
	for (unsigned n = 10; n < 2010; n++) {
		const uint64_t begins = tick(&p, n) + from_tick(&p);
		const uint64_t look = hz / 10000;
		struct frame_reading r = { 0 };
		bool exact;

		r.flushed = begins - look * (uint64_t)(1 + rand() % 60);
		r.before = begins - 1 - (uint64_t)rand() % look;
		r.seen = r.before + look + (n % 50 == 0 ? look * 20 : 0);       /* (now and then the thread is late by 2 ms) */
		counter(&p, r.seen + hz / 500000, &r);
		if (broken) {
			r.count = r.init;       /* a counter that stands */
		}
		const uint64_t taken = frame_taken(&c, &r, &exact);
		const uint64_t now = r.at + hz / 100000;
		const uint64_t shown = frame_tell(&c, taken, now);

		exact_frames += exact;
		CHECK(shown <= now, "told a time to come");
		CHECK(shown > last, "went back at %u", n);
		if (exact) {
			double off = us(&p, (double)shown - ((double)begins - (double)c.lead));

			worst = off < 0 ? (-off > worst ? -off : worst) : off > worst ? off : worst;
			if (last != 0) {
				double d = us(&p, (double)(shown - last) - p.period);

				jitter = d < 0 ? (-d > jitter ? -d : jitter) : d > jitter ? d : jitter;
			}
		}
		last = shown;
	}
	if (broken) {
		CHECK(exact_frames == 0, "a standing counter believed %u times", exact_frames);
		return;
	}
	CHECK(exact_frames == 2000, "only %u of 2000 exact", exact_frames);
	CHECK(worst < 8, "off by %.2f us", worst);
	CHECK(jitter < 8, "jitter %.2f us", jitter);
	if (rate < 126 && rate > 114) {
		CHECK(us(&p, c.period) - 1e6 / rate < 2 && us(&p, c.period) - 1e6 / rate > -2, "period %.2f us at %.2f Hz", us(&p, c.period), rate);
	}
}

int
main(void)
{
	static const uint64_t clocks[] = { 19200000, 24000000, 1000000000 };

	for (unsigned i = 0; i < 3; i++) {
		steady(clocks[i], 120.0, false);
		steady(clocks[i], 120.56, false);
		steady(clocks[i], 119.3, false);
		steady(clocks[i], 120.56, true);
	}

	/* copied pictures: the refresh after the copy, told the lead before it, never a time to come, the same refresh the same time */
	{
		struct panel p = { 19200000, 19200000ull * 50, 19200000 / 120.56 };
		struct frame_clock c;
		uint64_t told = 0, last_begins = 0;
		unsigned same = 0;

		frame_clock_init(&c, p.hz, 120, FRAME_LEAD_US);
		c.period = (uint64_t)p.period;
		for (unsigned n = 0; n < 3000; n++) {
			const uint64_t now = tick(&p, 10) + n * 61441ull;       /* 3.2 ms apart */
			struct frame_reading r = { 0 };
			struct frame_reading none = { 0 };

			counter(&p, now, &r);
			const uint64_t taken = frame_copied(&c, &r, now + 20), shown = frame_tell(&c, taken, now + 20);
			uint64_t begins = tick(&p, 0) + from_tick(&p);

			for (uint64_t k = 1; begins <= now; k++) {
				begins = tick(&p, k) + from_tick(&p);
			}
			CHECK(taken + 200 > begins && taken < begins + 200, "copied: %.1f us off", us(&p, (double)taken - (double)begins));
			CHECK(shown <= now + 20 && shown >= told, "copied: told %" PRIu64 " at %" PRIu64 " after %" PRIu64, shown, now, told);
			if (begins == last_begins && shown == told) {
				same++;
			}
			last_begins = begins;
			told = shown;
			CHECK(frame_copied(&c, &none, now) == now && frame_copied(&c, NULL, now) == now, "no counter, not the time itself");
		}
		CHECK(same > 500, "the same refresh told as another: %u", same);
	}

	/* the counter: running on without a tick, or not running */
	{
		struct frame_clock c;
		struct frame_reading r = { .at = 1u << 30, .vsync = VSYNC, .init = INIT, .start = START, .count = 0xffff };
		bool exact;

		frame_clock_init(&c, 19200000, 120, 99999);
		CHECK(c.lead == 19200000ull * FRAME_LEAD_MOST_US / 1000000, "lead not held");
		CHECK(frame_last_start(&c, &r) == 0, "a counter without a tick believed");
		r.count = INIT - 1;
		CHECK(frame_last_start(&c, &r) == 0, "a count under its beginning believed");
		r.count = INIT + 100;
		CHECK(frame_last_start(&c, &r) != 0, "a good one not believed");
		r.vsync = 1u << 20;
		CHECK(frame_last_start(&c, &r) == 0, "no clocks a count");
		r.vsync = VSYNC;
		r.seen = 0;                     /* a flush never taken */
		CHECK(frame_taken(&c, &r, &exact) == 0 && !exact, "never taken, yet told");
		frame_clock_init(&c, 19200000, 240, 8000);
		CHECK(c.lead < c.nominal, "a lead longer than a refresh");
	}

	/* what the client asked for */
	CHECK(frame_requested(0, 1000, 100) == 0 && frame_requested(1050, 1000, 100) == 1050 && frame_requested(950, 1000, 100) == 950 &&
	    frame_requested(1100, 1000, 100) == 0 && frame_requested(900, 1000, 100) == 0 && frame_requested(~0ull, 1000, 100) == 0, "requested");

	/* the names and the message, as iOS 27's framework reads them */
	{
		uint64_t out[2] = { 9, 9 }, words[FRAME_MESSAGE_WORDS];
		const uint64_t values[FRAME_FIELDS] = { 0x1122334455667788ull, 0xaabbccdd00000001ull, 7 };
		char name[FRAME_NAME_BYTES];

		frame_supported(0, out, name);
		CHECK(out[0] == 3 && out[1] == 0 && strcmp(name, "Presentation_time") == 0, "%s", name);
		frame_supported(2, out, name);
		CHECK(strcmp(name, "Last_Fence_or_Event_Time") == 0, "%s", name);
		frame_supported(3, out, name);
		CHECK(out[0] == 3 && name[0] == 0, "past the last");
		CHECK(frame_message(0, 5, values, words) == 0 && frame_message(8, 5, values, words) == 0, "nothing asked for, yet sent");
		CHECK(frame_message(~0u, 5, values, words) == 8 && words[0] == 0x80000007 && words[1] == 5 && words[2] == 0x55667788 &&
		    words[3] == 0x11223344 && words[4] == 1 && words[5] == 0xaabbccdd && words[6] == 7 && words[7] == 0, "all three");
		CHECK(frame_message(5, 6, values, words) == 6 && words[0] == 0x80000005 && words[4] == 7, "two of three");
	}

	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}
