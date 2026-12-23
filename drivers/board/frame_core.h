/*
 * When a picture was shown, as told to CoreAnimation (boot-arg fb_frameinfo=1): the arithmetic alone, apart from any hardware and
 * from the kernel: workbench/frame_test.c compiles the same file. Used by board/backlight.c (which reads the numbers) and
 * iokit/MiniIOMobileFramebuffer.cpp (which sends them).
 *
 * QuartzCore asks the display which fields it can report (IOMobileFramebuffer selector 74), takes notifications of type 3
 * (selector 72) and turns fields on (selector 73). Its frame_info_callback puts the presentation time into the display's shared
 * timing page, from which the window server's heartbeat and every CADisplayLink take their phase and period. Without a field
 * offered the heartbeat runs on its own at the mode's 120.0 a second while the panel refreshes at a slightly other rate, and its
 * phase against the panel wanders through a whole refresh again and again.
 *
 * The way it works, the fields and the lead are from HackiOS for the Redmi K90 Pro Max (iola1999/hackios-xnu-kernel, commit
 * 8df78e8, xnu/files/iokit/Kernel/MiniFramebufferFrameInfo.inc), there read from iOS 26 (23G90). Every selector, name and the
 * message below were read again in iOS 27's (24A437) IOMobileFramebuffer and QuartzCore. Other than there: the display's counter is
 * believed only as far as the flush agrees with it, and the time told never goes back.
 */
#ifndef _HAKIOS_FRAME_CORE_H
#define _HAKIOS_FRAME_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* the fields offered: a field's index is its bit in selector 73's mask and in the message's first word */
enum frame_field {
	FRAME_PRESENTED,
	FRAME_REQUESTED,
	FRAME_FENCE,
	FRAME_FIELDS
};
#define FRAME_FIELDS_ALL        ((1u << FRAME_FIELDS) - 1)
#define FRAME_NAME_BYTES        64              /* selector 74's structure: one name */
#define FRAME_MESSAGE_WORDS     (2 + 2 * FRAME_FIELDS)
#define FRAME_MESSAGE_HALVES    (1u << 31)      /* the values follow as two 32-bit halves each, the low one first */

#define FRAME_LEAD_US           5000            /* how long before the panel takes a picture the heartbeat is to fall */
#define FRAME_LEAD_MOST_US      8000
#define FRAME_XO_HZ             19200000u       /* what the interface's tear check counts in */

/*
 * One reading of the display. The interface's tear check counter is loaded with `init` by the panel's tick (TE), goes up by one
 * every `vsync` clocks of 19.2 MHz, and the display begins a frame, taking a flush that is waiting, as it passes `start`.
 */
struct frame_reading {
	uint64_t        flushed;        /* when the flush had been written (0: none, only the counter was read) */
	uint64_t        before;         /* the last time it was seen not taken yet */
	uint64_t        seen;           /* the first time it was seen taken; 0: it never was */
	uint64_t        at;             /* when the counter was read; 0: it was not */
	uint32_t        vsync, init, start, count;
};

struct frame_clock {
	uint64_t        hz;             /* absolute time units a second */
	uint64_t        nominal;        /* a refresh, as the mode has it */
	uint64_t        period;         /* ... and as measured */
	uint64_t        lead;
	uint64_t        exact;          /* the last start of a frame worked out from the counter (0: none) */
	uint64_t        told;           /* the last time told */
};

static inline void
frame_clock_init(struct frame_clock *c, uint64_t hz, uint32_t refresh, uint32_t lead_us)
{
	memset(c, 0, sizeof(*c));
	c->hz = hz;
	c->nominal = c->period = hz / (refresh != 0 ? refresh : 120);
	c->lead = hz * (lead_us < FRAME_LEAD_MOST_US ? lead_us : FRAME_LEAD_MOST_US) / 1000000;
	/* (a lead of a refresh and more would tell a time before the refresh before) */
	if (c->lead >= c->nominal) {
		c->lead = c->nominal - 1;
	}
}

/* The last start of a frame at or before the reading, by the counter; 0: it tells nothing. */
static inline uint64_t
frame_last_start(const struct frame_clock *c, const struct frame_reading *r)
{
	const uint64_t clocks = r->vsync & 0x7ffff;
	const uint32_t count = r->count & 0xffff, init = r->init & 0xffff, start = r->start & 0xffff;
	uint64_t since, from;

	if (r->at == 0 || clocks == 0 || count < init) {
		return 0;
	}
	since = (count - init) * clocks * c->hz / FRAME_XO_HZ;          /* since the panel's tick */
	from = start > init ? (start - init) * clocks * c->hz / FRAME_XO_HZ : 0;
	if (since > c->nominal * 3 / 2 || from >= c->nominal || since + c->period >= r->at) {
		return 0;                       /* (no tick for longer than a refresh: the counter runs free) */
	}
	return since >= from ? r->at - (since - from) : r->at + (from - since) - c->period;
}

/* A start worked out exactly: refreshes apart from the last one, the period follows by a sixteenth of the difference. */
static inline void
frame_clock_learn(struct frame_clock *c, uint64_t start)
{
	if (c->exact != 0 && start > c->exact) {
		const uint64_t apart = start - c->exact, refreshes = (apart + c->period / 2) / c->period;

		if (refreshes >= 1 && refreshes <= 8) {
			const int64_t off = (int64_t)(apart / refreshes) - (int64_t)c->period;
			const int64_t next = (int64_t)c->period + off / 16;
			const int64_t far = next - (int64_t)c->nominal, most = (int64_t)(c->nominal / 16);

			if (off <= most && off >= -most && far <= most && far >= -most) {
				c->period = (uint64_t)next;
			}
		}
	}
	c->exact = start;
}

/*
 * The refresh that took a flush. The counter's answer counts only if it lies between the last look that found the flush waiting and
 * the first that found it taken (both a look apart, 100 us); else the time it was seen. *EXACT: which of the two.
 */
static inline uint64_t
frame_taken(struct frame_clock *c, const struct frame_reading *r, bool *exact)
{
	const uint64_t slack = c->hz / 50000;                   /* 20 us: the counter's step and the reading's own time */
	const uint64_t start = frame_last_start(c, r);

	*exact = start != 0 && r->seen != 0 && start + slack >= r->before && start <= r->seen + slack;
	if (*exact) {
		frame_clock_learn(c, start);
		return start;
	}
	return r->seen;
}

/*
 * The time to tell for a picture taken by the refresh at TAKEN: the lead before it, and
 *  - never later than NOW (QuartzCore takes no time to come: add_timing());
 *  - never before the one told last (one earlier by a 16384th of a refresh and more makes it forget all it had), and exactly that
 *    one for the same refresh.
 */
static inline uint64_t
frame_tell(struct frame_clock *c, uint64_t taken, uint64_t now)
{
	uint64_t shown = taken > c->lead ? taken - c->lead : taken;

	while (shown > now && shown > c->period) {
		shown -= c->period;
	}
	if (shown > now) {
		shown = now;
	}
	if (c->told != 0 && c->told <= now && shown < c->told + c->period / 4) {
		shown = c->told;
	}
	c->told = shown;
	return shown;
}

/*
 * A picture the CPU copied into memory the display reads all the time, done at NOW: the next refresh shows it. R: the counter read
 * just now, or NULL / nothing in it.
 */
static inline uint64_t
frame_copied(const struct frame_clock *c, const struct frame_reading *r, uint64_t now)
{
	const uint64_t start = r != NULL ? frame_last_start(c, r) : 0;

	return start != 0 ? start + c->period : now;
}

/*
 * When the client meant the picture to be seen: the swap request's first number, continuous time like all of them. 0 if it is none
 * (not set, or more than a second from NOW, the same clock).
 */
static inline uint64_t
frame_requested(uint64_t asked, uint64_t now, uint64_t hz)
{
	return asked != 0 && asked + hz > now && asked < now + hz ? asked : 0;
}

/*
 * Selector 74. In: INDEX; out: how many fields there are, a second number and the field's name. That second number, with index 0, is
 * iOS 27's "send them through a shared queue" (_InfoKeyInitialize keeps it, and maps memory type 3 for a 1): always 0 here.
 */
static inline void
frame_supported(uint64_t index, uint64_t out[2], char name[FRAME_NAME_BYTES])
{
	static const char * const names[FRAME_FIELDS] = {
		"Presentation_time", "Requested_presentation", "Last_Fence_or_Event_Time",
	};

	out[0] = FRAME_FIELDS;
	out[1] = 0;
	memset(name, 0, FRAME_NAME_BYTES);
	if (index < FRAME_FIELDS) {
		for (unsigned i = 0; i < FRAME_NAME_BYTES - 1 && names[index][i] != 0; i++) {
			name[i] = names[index][i];
		}
	}
}

/* The message of type 3 (FrameInfoNotifyFunc): the fields of MASK, the lowest bit first. Its number of words; 0: nothing to send. */
static inline unsigned
frame_message(uint32_t mask, uint32_t swap, const uint64_t values[FRAME_FIELDS], uint64_t words[FRAME_MESSAGE_WORDS])
{
	unsigned n = 2;

	mask &= FRAME_FIELDS_ALL;
	if (mask == 0) {
		return 0;
	}
	words[0] = mask | FRAME_MESSAGE_HALVES;
	words[1] = swap;
	for (unsigned i = 0; i < FRAME_FIELDS; i++) {
		if (mask & 1u << i) {
			words[n++] = (uint32_t)values[i];
			words[n++] = values[i] >> 32;
		}
	}
	return n;
}

#endif /* _HAKIOS_FRAME_CORE_H */
