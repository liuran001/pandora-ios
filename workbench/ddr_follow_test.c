/* board/ddr_follow_core.h: which clock the memory is asked for (y700-gen5-macos, tests/memory_policy.cpp, made C); board/rpmh_votes.h */
#include <stdio.h>
#include "board/ddr_follow_core.h"
#include "board/rpmh_votes.h"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("line %d: %s\n", __LINE__, #c); } } while (0)

static uint32_t
settle(struct ddr_look l)
{
	struct ddr_governor g = { 0, 0, 0 };

	for (int i = 0; i < 20; i++) {
		ddr_next(&g, &l);
	}
	return g.now;
}

int
main(void)
{
	const struct ddr_look rest = { { 700, 700 }, { 5, 5 }, 100, true, false, false, false };
	struct ddr_look l = rest, calm = rest;
	struct ddr_governor g = { 0, 0, 0 };

	for (uint32_t r = 1; r <= DDR_TOP; r++) {
		CHECK(ddr_rungs[r].memory > ddr_rungs[r - 1].memory && ddr_rungs[r].cache >= ddr_rungs[r - 1].cache);
	}
	CHECK(ddr_rung_at(ddr_prime, 614) == 1 && ddr_rung_at(ddr_prime, 615) == 2 && ddr_rung_at(ddr_prime, 4366) == DDR_TOP);
	CHECK(ddr_rung_at(ddr_main, 3628) == 6 && ddr_rung_at(ddr_main, 340) == 1);
	CHECK(settle(rest) == 0);
	l.moving = true; CHECK(settle(l) == 3);
	l.touched = true; CHECK(settle(l) == 4);
	l.lit = false; CHECK(settle(l) == 0);
	l = rest; l.mhz[1] = 4386; l.busy[1] = 100;
	l.bandwidth = 50; CHECK(settle(l) == 4);                /* only computes */
	l.bandwidth = 700; CHECK(settle(l) == DDR_TOP);         /* waits for the memory */
	l.bandwidth = DDR_UNKNOWN; CHECK(settle(l) == DDR_TOP);
	l.saving = true; CHECK(settle(l) == 5);
	l.saving = false; l.lit = false; CHECK(settle(l) == 4);
	l = rest; l.bandwidth = 9900; CHECK(settle(l) == 3);    /* two fifths of 24.9 GB/s at 1555 MHz */
	l.bandwidth = 10000; CHECK(settle(l) == 4);
	l.bandwidth = 33000; CHECK(settle(l) == DDR_TOP);
	l.bandwidth = 200000; CHECK(settle(l) == DDR_TOP);
	for (uint32_t b = 0, last = 0; b < 60000; b += 97) {    /* more bandwidth never means less */
		uint32_t r;

		l.bandwidth = b;
		r = settle(l);
		CHECK(r >= last);
		last = r;
	}
	/* up at once, down after five calm looks and then only to the most that was wanted meanwhile */
	l = rest; l.mhz[1] = 4386; l.busy[1] = 100; l.bandwidth = 5000;
	CHECK(ddr_next(&g, &l) == DDR_TOP);
	calm.moving = true;
	for (int i = 0; i < 4; i++) {
		CHECK(ddr_next(&g, &calm) == DDR_TOP);
	}
	CHECK(ddr_next(&g, &rest) == 3);
	for (int i = 0; i < 4; i++) {
		CHECK(ddr_next(&g, &rest) == 3);
	}
	CHECK(ddr_next(&g, &rest) == 0);
	/* votes, by the formula of Linux's bcm-voter */
	CHECK(ddr_bcm_vote(0, 4000000, 4) == 1u << 30 && ddr_bcm_vote(5333000, 4000000, 4) == (3u << 29 | 5333));
	CHECK(ddr_bcm_vote(547000, 4000000, 4) == (3u << 29 | 547) && (ddr_bcm_vote(5333000, 1000, 32) & 0x3fff) == 0x3fff);
	/* what counts as held in the census */
	CHECK(hakios_vote_holds(5, 0x50000, 3u << 29 | 0x400 << 14 | 0x400) && !hakios_vote_holds(5, 0x50000, 1u << 30));
	CHECK(!hakios_vote_holds(5, 0x50000, 3u << 29) && hakios_vote_holds(3, 0x30010, 4) && !hakios_vote_holds(3, 0x30010, 0));
	CHECK(hakios_vote_holds(4, 0x40004, 1) && !hakios_vote_holds(4, 0x40000, 1800) && !hakios_vote_holds(4, 0x40004, 0));
	printf("ddr_follow_test: %s\n", failures ? "FAILED" : "passed");
	return failures != 0;
}
