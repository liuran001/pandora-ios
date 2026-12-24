/* Host tests of the tap that wakes the display (userland/userland/src/tap_wake.h). */
#include <stdio.h>

#include "tap_wake.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static bool
tap(struct tap_wake *w, uint64_t at, uint32_t there, uint32_t slide, bool covered)
{
	tap_wake_down(w, 0, 30000, 30000, at, 1000);
	tap_wake_move(w, 30000 + slide, 30000);
	return tap_wake_up(w, 0, 30000, 30000, at + there, covered);
}

int
main(void)
{
	struct tap_wake w = { 0 };

	CHECK(!tap(&w, 1500, 80, 0, false));            /* the hand that has just locked the phone */
	CHECK(tap(&w, 1600, 80, 0, false));
	CHECK(!tap(&w, 2000, 80, 0, false));            /* the second half of a double tap */
	CHECK(tap(&w, 2880, 80, 500, false));
	CHECK(!tap(&w, 10000, 5, 0, false));            /* noise */
	CHECK(!tap(&w, 11000, 900, 0, false));          /* a hand that rests */
	CHECK(!tap(&w, 13000, 80, 9000, false));        /* a brush, though it ends where it began */
	CHECK(!tap(&w, 14000, 80, 0, true));            /* in a pocket */
	CHECK(tap(&w, 15000, 80, 0, false));
	/* two fingers: neither */
	tap_wake_down(&w, 0, 1, 1, 20000, 1000);
	tap_wake_down(&w, 1, 9, 9, 20010, 1000);
	CHECK(!tap_wake_up(&w, 0, 1, 1, 20080, false));
	CHECK(!tap_wake_up(&w, 1, 9, 9, 20090, false));
	CHECK(w.fingers == 0 && tap(&w, 22000, 80, 0, false));
	CHECK(w.taps == 4 && w.passed_over == 8);
	printf("tap_wake_test: %s\n", failures == 0 ? "passed" : "FAILED");
	return failures != 0;
}
