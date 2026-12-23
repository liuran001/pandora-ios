/*
 * A finger that rests is told again 60 times a second (boot-arg touch_hold=1, off by default): plain arithmetic, for
 * synaptics.c and workbench/touch_hold_test.c.
 *
 * The idea is UniXNU-fuxi's (UniXNU__UniXNU-fuxi, package/FuxiTouchProbe.cpp maybeKeepalive(), commit cd338c7): their
 * chip's reports of a still finger are equal to one another, equal reports went no further than HID, and iOS then heard
 * nothing of a finger held down: the pause of "swipe up and hold", the long press. They move x by one unit in turn. One unit
 * here is a 65535th of the screen's width, a fiftieth of a pixel, and it is taken back 16 ms later: a finger never drifts.
 *
 * Two cases, counted apart, since which of them this phone's chip has is not known:
 *   equal   the chip reports, but the very same place: every 16 ms such a report goes on moved by one unit
 *   quiet   the chip says nothing for 16 ms with a finger down: the last place is told again. The driver's own rule stays:
 *           after TOUCH_STALE_MS without a report the finger is let go (the report of its lift was lost)
 */
#ifndef HAKIOS_TOUCH_HOLD_H
#define HAKIOS_TOUCH_HOLD_H

#include <stdbool.h>
#include <stdint.h>

#define TOUCH_HOLD_MS           16

struct touch_hold {
	uint32_t x, y;                  /* where the chip last had the finger (0 to 65535) */
	uint64_t told;                  /* when it was last posted somewhere else than before, in ms */
	bool moved_one;                 /* ... and that was a unit aside */
	uint32_t equal, quiet;          /* how often each case was met */
};

static inline uint32_t
touch_hold_nudge(struct touch_hold *h, uint64_t now)
{
	h->told = now;
	h->moved_one = !h->moved_one;
	return !h->moved_one ? h->x : h->x < 65535 ? h->x + 1 : h->x - 1;
}

/* The chip has reported the finger at X, Y (DOWN: it has just landed): the x to post. */
static inline uint32_t
touch_hold_report(struct touch_hold *h, bool down, uint32_t x, uint32_t y, uint64_t now)
{
	if (!down && x == h->x && y == h->y) {
		if (now - h->told < TOUCH_HOLD_MS) {
			return h->moved_one ? (x < 65535 ? x + 1 : x - 1) : x;
		}
		h->equal++;
		return touch_hold_nudge(h, now);
	}
	h->x = x;
	h->y = y;
	h->told = now;
	h->moved_one = false;
	return x;
}

/* The finger is down and nothing was read: whether to tell it again now, and at which X. */
static inline bool
touch_hold_due(struct touch_hold *h, uint64_t now, uint32_t *x)
{
	if (now - h->told < TOUCH_HOLD_MS) {
		return false;
	}
	h->quiet++;
	*x = touch_hold_nudge(h, now);
	return true;
}

#endif /* HAKIOS_TOUCH_HOLD_H */
