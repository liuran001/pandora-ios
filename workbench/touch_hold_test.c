/*
 * Host tests of the resting finger (drivers/board/touch_hold.h): what goes on to iOS while the chip repeats itself or is
 * quiet, over some seconds of a finger held.
 */
#include <stdio.h>

#include "board/touch_hold.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int
main(void)
{
	struct touch_hold h = { 0 };
	uint32_t x, last, changes = 0;
	uint64_t now = 5000;

	/* it lands and slides: what the chip says, unchanged */
	CHECK(touch_hold_report(&h, true, 100, 200, now) == 100, "landed elsewhere");
	for (uint32_t i = 1; i <= 50; i++) {
		CHECK(touch_hold_report(&h, false, 100 + i, 200, now += 8) == 100 + i, "a slide changed at %u", i);
	}
	CHECK(h.equal == 0 && h.quiet == 0, "a slide counted as a rest");

	/* it rests, the chip repeating the place 120 times a second: a change about 60 times a second, never further than one unit */
	last = 150;
	for (uint32_t i = 0; i < 240; i++) {
		x = touch_hold_report(&h, false, 150, 200, now += 8);
		CHECK(x == 150 || x == 151, "at %u", x);
		changes += x != last;
		last = x;
	}
	CHECK(changes >= 115 && changes <= 125 && h.equal == changes, "%u changes in two seconds of equal reports", changes);

	/* it rests and the chip is quiet, looked at every 2 ms */
	changes = 0;
	for (uint32_t i = 0; i < 1000; i++) {
		if (touch_hold_due(&h, now += 2, &x)) {
			CHECK(x != last && (x == 150 || x == 151), "told again at %u after %u", x, last);
			last = x;
			changes++;
		}
	}
	CHECK(changes >= 120 && changes <= 126 && h.quiet == changes, "%u changes in two seconds of a quiet chip", changes);

	/* it moves on: at once where the chip has it, and only then counted anew */
	CHECK(touch_hold_report(&h, false, 149, 200, ++now) == 149, "moved on elsewhere");
	CHECK(!touch_hold_due(&h, now + 15, &x) && touch_hold_due(&h, now + 16, &x) && x == 150, "after the move: %u", x);

	/* the screen's right edge: a unit inwards */
	CHECK(touch_hold_report(&h, true, 65535, 9, now += 100) == 65535, "the edge");
	CHECK(touch_hold_report(&h, false, 65535, 9, now += 16) == 65534 && touch_hold_report(&h, false, 65535, 9, now += 16) == 65535,
	    "over the edge");

	/* the same finger again at the very same place: landing is never moved */
	CHECK(touch_hold_report(&h, true, 65535, 9, now += 500) == 65535, "a second landing moved");
	printf(failures ? "touch_hold_test: %d failed\n" : "touch_hold_test: passed\n", failures);
	return failures != 0;
}
