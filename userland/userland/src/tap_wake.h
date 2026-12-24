/*
 * Which touch of the dark screen wakes it (boot-arg tap_wake=1, off by default): plain arithmetic, for input_thread() (inject.c) and
 * workbench/tap_wake_test.c.
 *
 * Without it every finger that lands wakes the display, also one through a pocket's cloth or the hand that has just pressed the side
 * button. With it: one finger alone, there for 20 to 400 ms and hardly moved, not in the first 600 ms of the dark, not twice within 1.2 s,
 * and nothing in front of the proximity sensor. When iOS wants taps at all is its own affair, as before ("TouchDetectionMode").
 *
 * The waits after the lock and after a wake are UniXNU-fuxi's (package/FuxiTapToWakeCore.h, 2e82616, BSD-2-Clause-Patent), which wakes as
 * the finger lands; that it must lift again, and the proximity sensor, are ours.
 */
#ifndef TAP_WAKE_H
#define TAP_WAKE_H

#include <stdbool.h>
#include <stdint.h>

#define TAP_WAKE_GRACE_MS       600             /* after the display went off */
#define TAP_WAKE_AGAIN_MS       1200            /* after a wake: a double tap must not lock the phone again */
#define TAP_WAKE_LEAST_MS       20
#define TAP_WAKE_MOST_MS        400
#define TAP_WAKE_MOVE           3000            /* of 65535: some 3 mm across, 7 along */

struct tap_wake {
	uint32_t fingers;                       /* those down since the display is off, a bit each */
	bool clean;                             /* the one that is down may still become a tap */
	uint32_t finger, x, y;
	uint64_t down_ms, woke_ms;
	uint32_t taps, passed_over;
};

/* a finger lands at NOW; the display is off since OFF */
static inline void
tap_wake_down(struct tap_wake *w, uint32_t finger, uint32_t x, uint32_t y, uint64_t now, uint64_t off)
{
	w->clean = w->fingers == 0 && now - off >= TAP_WAKE_GRACE_MS && (w->woke_ms == 0 || now - w->woke_ms >= TAP_WAKE_AGAIN_MS);
	w->fingers |= 1u << (finger & 31);
	w->finger = finger;
	w->x = x;
	w->y = y;
	w->down_ms = now;
}

static inline void
tap_wake_move(struct tap_wake *w, uint32_t x, uint32_t y)
{
	if ((x > w->x ? x - w->x : w->x - x) > TAP_WAKE_MOVE || (y > w->y ? y - w->y : w->y - y) > TAP_WAKE_MOVE) {
		w->clean = false;
	}
}

/* it lifts: true, the display is to be woken */
static inline bool
tap_wake_up(struct tap_wake *w, uint32_t finger, uint32_t x, uint32_t y, uint64_t now, bool covered)
{
	uint64_t there = now - w->down_ms;
	bool wakes;

	tap_wake_move(w, x, y);
	w->fingers &= ~(1u << (finger & 31));
	wakes = w->clean && w->fingers == 0 && finger == w->finger && !covered && there >= TAP_WAKE_LEAST_MS && there <= TAP_WAKE_MOST_MS;
	w->clean = false;
	if (wakes) {
		w->woke_ms = now;
		w->taps++;
	} else {
		w->passed_over++;
	}
	return wakes;
}

#endif /* TAP_WAKE_H */
