/*
 * (2026-12-24, boot-arg prime_rest=1, off by default) The prime cores left out while the main ones have room.
 *
 * Two cores of six and two cost several times what the others do for the same work, and woken for a moment each they keep their
 * whole group's clock and voltage up. iola1999's K90 (SM8750, docs of iola1999/hackios-redmi-k90-annibale) measured 0.40 W less while
 * scrolling with them left out; what it is worth on the SM8850 is not known, so it is to be measured. The idea alone is theirs.
 *
 * Asked every look (20 ms) of the prime cores' governor (scmi_perf.c). Given back when a main core is full at its group's highest
 * speed two looks in a row (one thread wants more than a main core has), or when all of them are busy; left out again after a second
 * in which what the prime cores did would have fitted on the main ones with room to spare. board/thermal.c tells the scheduler: heat and
 * Low Power Mode keep them out whatever is said here.
 */
#ifndef HAKIOS_PRIME_REST_H
#define HAKIOS_PRIME_REST_H

#include <stdbool.h>
#include <stdint.h>

#define PRIME_REST_FULL         90      /* percent busy: that main core has no more to give ... */
#define PRIME_REST_FULL_LOOKS   2       /* ... that many looks in a row */
#define PRIME_REST_ALL          75      /* the least busy main core's: they are all taken */
#define PRIME_REST_FITS         60      /* percent of a main core at its highest speed the prime cores' work would have filled */
#define PRIME_REST_CALM_LOOKS   50      /* looks in a row (1 s) */

struct prime_rest {
	bool resting;
	uint32_t full, calm;
};

struct prime_rest_look {
	uint32_t main_most, main_least;         /* percent busy: the busiest main core's, the least busy one's */
	uint32_t main_khz, main_top_khz;        /* their speed, and the highest they may have now */
	uint32_t prime_most, prime_khz;         /* the busiest prime core's percent, at that speed */
};

/* one look; true when the prime cores are to be left out from now on */
static inline bool
prime_rest_next(struct prime_rest *r, const struct prime_rest_look *l)
{
	const bool one = l->main_most >= PRIME_REST_FULL && l->main_khz >= l->main_top_khz, all = l->main_least >= PRIME_REST_ALL;

	if (r->resting) {
		r->full = one ? r->full + 1 : 0;
		if (all || r->full >= PRIME_REST_FULL_LOOKS) {
			r->resting = false;
			r->full = r->calm = 0;
		}
		return r->resting;
	}
	if (l->main_top_khz == 0) {
		r->calm = 0;            /* (its speeds are not known: never) */
		return false;
	}
	if (!one && !all && (uint64_t)l->prime_most * l->prime_khz <= (uint64_t)PRIME_REST_FITS * l->main_top_khz) {
		r->calm++;
	} else {
		r->calm = 0;
	}
	if (r->calm >= PRIME_REST_CALM_LOOKS) {
		r->resting = true;
		r->full = r->calm = 0;
	}
	return r->resting;
}

#endif /* HAKIOS_PRIME_REST_H */
