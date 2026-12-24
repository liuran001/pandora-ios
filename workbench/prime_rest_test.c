/* board/prime_rest.h: when the prime cores are left out, and when they come back */
#include <stdio.h>
#include "board/prime_rest.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static bool
run(struct prime_rest *r, struct prime_rest_look l, unsigned looks)
{
	bool out = r->resting;

	for (unsigned i = 0; i < looks; i++) {
		out = prime_rest_next(r, &l);
	}
	return out;
}

int
main(void)
{
	const struct prime_rest_look still = { 5, 0, 1200000, 3033600, 5, 1977600 }, scroll = { 55, 20, 2000000, 3033600, 40, 1977600 },
	    one = { 97, 3, 3033600, 3033600, 0, 1977600 }, climbing = { 97, 3, 1800000, 3033600, 0, 1977600 },
	    all = { 88, 80, 2400000, 3033600, 0, 1977600 }, heavy = { 40, 10, 2000000, 3033600, 70, 4400000 },
	    unknown = { 5, 0, 1200000, 0, 0, 1977600 }, held = { 97, 3, 2611200, 2611200, 0, 1977600 };
	struct prime_rest r = { false, 0, 0 };

	CHECK(!run(&r, still, PRIME_REST_CALM_LOOKS - 1), "out before a second");
	CHECK(run(&r, still, 1), "not out after a second of nothing");
	CHECK(run(&r, scroll, 1000), "a scroll the main cores carry brought them back");
	CHECK(run(&r, climbing, 1000), "a main core still climbing to its speed brought them back");
	CHECK(run(&r, one, 1), "back at the first full look");
	CHECK(!run(&r, one, 1), "not back at the second");
	CHECK(!run(&r, heavy, 1000), "out while they do more than a main core could");
	CHECK(!run(&r, still, 49) && !run(&r, one, 1) && !run(&r, still, 49) && run(&r, still, 1), "the calm looks are not in a row");
	CHECK(run(&r, one, 1) && run(&r, still, 1) && run(&r, one, 1), "full looks not in a row brought them back");
	CHECK(!run(&r, all, 1), "all main cores busy, and not back at once");
	CHECK(!run(&r, unknown, 1000), "out with the main cores' speeds not known");
	CHECK(run(&r, still, 50) && !run(&r, held, 2), "the main cores held at a lower speed: that is full as well");
	printf("prime_rest_test: %s\n", failures ? "FAILED" : "passed");
	return failures != 0;
}
