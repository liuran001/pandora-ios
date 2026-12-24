/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * How fast the memory and the system cache in front of it should run for what the processors do (board/ddr_follow.h has the
 * registers). juniorWee's y700-gen5-macos, BaldurPower/MemoryPolicy.h, made C: the same tables (qcom,memlat and qcom,llcc-ddr-vote of the
 * SM8850's device tree) and the same rules. Nothing here touches hardware (workbench/ddr_follow_test.c).
 */
#ifndef HAKIOS_DDR_FOLLOW_CORE_H
#define HAKIOS_DDR_FOLLOW_CORE_H

#include <stdbool.h>
#include <stdint.h>

struct ddr_rung { uint32_t cache, memory; };                    /* kHz; 0: no request */
static const struct ddr_rung ddr_rungs[] = { {0, 0}, {350000, 547000}, {350000, 1353000}, {533000, 1555000}, {605600, 2092000},
	{806000, 3187000}, {933000, 3686000}, {1066000, 4224000}, {1211000, 4780000}, {1350000, 5333000} };
#define DDR_TOP         ((uint32_t)(sizeof(ddr_rungs) / sizeof(ddr_rungs[0])) - 1)

struct ddr_step { uint32_t mhz, rung; };                        /* a core with up to that clock is served by that rung */
static const struct ddr_step ddr_main[] = { {787, 1}, {960, 2}, {1200, 3}, {1536, 4}, {2534, 5}, {~0u, 6} };
static const struct ddr_step ddr_prime[] = { {614, 1}, {864, 2}, {1382, 4}, {2131, 5}, {2726, 6}, {3514, 7}, {3917, 8}, {~0u, 9} };
static const struct ddr_step ddr_compute[] = { {2031, 1}, {~0u, 4} };   /* much work, but hardly any of it needs the memory */

#define DDR_UNKNOWN     (~0u)
#define DDR_BUSY        25      /* percent; below that a core's clock says nothing about its need */
#define DDR_MISSES      400     /* MB/s; a core that only waits for single lines reads 600 and more */
#define DDR_PATIENCE    5       /* looks */

static inline uint32_t
ddr_rung_at(const struct ddr_step *s, uint32_t mhz)
{
	while (mhz > s->mhz) {
		s++;                    /* (the last is ~0u) */
	}
	return s->rung;
}

struct ddr_look {
	uint32_t mhz[2], busy[2];       /* of the main and the prime cores; percent of the busiest core */
	uint32_t bandwidth;             /* MB/s since the last look, or DDR_UNKNOWN */
	bool lit, touched, moving, saving;      /* the panel; a finger just now; ... a little while ago; Low Power Mode or heat */
};

struct ddr_governor { uint32_t now, calm, most; };

/* the rung wanted from now on: up at once, down after five calm looks and only to the most that was wanted in them */
static inline uint32_t
ddr_next(struct ddr_governor *g, const struct ddr_look *l)
{
	uint32_t want = !l->lit ? 0 : l->touched ? 4 : l->moving ? 3 : 0, cap;
	const bool misses = l->bandwidth == DDR_UNKNOWN || l->bandwidth >= DDR_MISSES;

	for (unsigned c = 0; c < 2; c++) {
		uint32_t r;

		if (l->busy[c] < DDR_BUSY) {
			continue;
		}
		r = ddr_rung_at(!misses ? ddr_compute : c ? ddr_prime : ddr_main, l->mhz[c]);
		want = r > want ? r : want;
	}
	if (l->bandwidth != DDR_UNKNOWN) {      /* at most two fifths of what the memory can carry: 16 bytes a tick */
		for (uint32_t r = want; r <= DDR_TOP; r++) {
			want = r;
			if ((uint64_t)l->bandwidth * 1000 * 5 <= (uint64_t)ddr_rungs[r].memory * 16 * 2 || (r == 0 && l->bandwidth < 2000)) {
				break;
			}
		}
	}
	cap = !l->lit ? 4 : l->saving ? 5 : DDR_TOP;
	want = want > cap ? cap : want;
	if (want >= g->now) {
		g->calm = g->most = 0;
		return g->now = want;
	}
	g->most = want > g->most ? want : g->most;
	if (++g->calm >= DDR_PATIENCE) {
		g->now = g->most;
		g->calm = g->most = 0;
	}
	return g->now;
}

/* As Linux's bcm-voter and dcvs_fp: committed, valid, no average, a peak in the bus's own unit. 0 kHz: the vote is taken back. */
static inline uint32_t
ddr_bcm_vote(uint32_t khz, uint32_t unit, uint32_t width)
{
	uint64_t peak;

	if (khz == 0 || unit == 0) {
		return 1u << 30;
	}
	peak = ((uint64_t)khz * width * 1000 + unit - 1) / unit;
	return 1u << 30 | 1u << 29 | (uint32_t)(peak > 0x3fff ? 0x3fff : peak);
}

#endif /* HAKIOS_DDR_FOLLOW_CORE_H */
