/*
 * Threads that sleep until their interrupt: see irq_wait.h.
 *
 * How often each one wakes and why: a line per source after 10, 40 and 100 seconds and then every five minutes, and at any time
 * in the sysctl kern.hakios.irq_wakes (since the source's start). Nothing here runs until a driver starts a source, which
 * takes a boot-arg of its own (irq_ipcc=1, wifi_irq=1).
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "irq_wait.h"
#include "log.h"

extern void hakios_mpss_note(const char *line);         /* mpss.c: the ring of lines that is kept on the disk */

static struct hakios_irq_source *volatile irq_sources;  /* never taken off: they are the drivers' statics */
static volatile uint64_t irq_next_line;                 /* mach time; 0: none yet */
static uint32_t irq_lines;

static void __printflike(1, 2)
irq_say(const char *format, ...)
{
	char line[320];
	va_list list;

	va_start(list, format);
	(void)vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	(void)hakios_say("%s", line);
	hakios_mpss_note(line);
}

static uint64_t
irq_mach(uint64_t ms)
{
	uint64_t mach;

	nanoseconds_to_absolutetime(ms * NSEC_PER_MSEC, &mach);
	return mach;
}

static uint32_t
irq_ms_since(uint64_t start)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	return (uint32_t)MIN(ns / NSEC_PER_MSEC, (uint64_t)UINT32_MAX);
}

/* "12.3 rings, 14.0 wakes (11.0 rung, 0.5 ours, 2.5 slow, 0.0 looks) a second" */
static int
irq_rates(char *line, size_t size, const struct hakios_irq_counts *n, uint32_t ms)
{
	const uint32_t what[6] = { n->rings, n->by_ring + n->by_kick + n->by_slow + n->by_poll, n->by_ring, n->by_kick, n->by_slow,
		n->by_poll };
	uint32_t tenths[6];

	for (unsigned i = 0; i < 6; i++) {
		tenths[i] = (uint32_t)((uint64_t)what[i] * 10000 / MAX(ms, 1u));
	}
	return snprintf(line, size, "%u.%u rings, %u.%u wakes a second (%u.%u rung, %u.%u ours, %u.%u slow looks, %u.%u short looks)",
	    tenths[0] / 10, tenths[0] % 10, tenths[1] / 10, tenths[1] % 10, tenths[2] / 10, tenths[2] % 10, tenths[3] / 10,
	    tenths[3] % 10, tenths[4] / 10, tenths[4] % 10, tenths[5] / 10, tenths[5] % 10);
}

static struct hakios_irq_counts
irq_counts(const struct hakios_irq_source *s)
{
	return (struct hakios_irq_counts){ s->n.rings, s->n.by_ring, s->n.by_kick, s->n.by_slow, s->n.by_poll, s->n.misses };
}

/* The lines, when it is time for them; said by whichever thread comes by first. */
static void
irq_line(void)
{
	static uint64_t before;
	const uint64_t now = mach_absolute_time(), due = irq_next_line;
	uint32_t ms;

	if (due == 0 || now < due || !os_atomic_cmpxchg(&irq_next_line, due, UINT64_MAX, acq_rel)) {
		return;
	}
	ms = irq_ms_since(before);
	for (struct hakios_irq_source *s = irq_sources; s != NULL; s = s->next) {
		struct hakios_irq_counts all = irq_counts(s), n = { all.rings - s->said.rings, all.by_ring - s->said.by_ring,
			all.by_kick - s->said.by_kick, all.by_slow - s->said.by_slow, all.by_poll - s->said.by_poll,
			all.misses - s->said.misses };
		char rates[160];

		s->said = all;
		(void)irq_rates(rates, sizeof(rates), &n, before == 0 ? irq_ms_since(s->since) : MIN(ms, irq_ms_since(s->since)));
		irq_say("irq: %s: %s; %u missed%s%s\n", s->name, rates, n.misses, s->live ? "" : "; LOOKS AS BEFORE: ",
		    s->live ? "" : s->why != NULL ? s->why : "stopped");
	}
	before = now;
	irq_lines++;
	os_atomic_store(&irq_next_line, now + irq_mach(irq_lines == 1 ? 30000 : irq_lines == 2 ? 60000 : 300000), release);
}

/* Why it fell back, once, from its own thread. */
static void
irq_fall_said(struct hakios_irq_source *s)
{
	if (s->live == 0 && s->why != NULL && !s->why_said) {
		s->why_said = true;
		irq_say("irq: %s: BACK TO LOOKING, as without the interrupt: %s\n", s->name, s->why);
	}
}

void
hakios_irq_source_start(struct hakios_irq_source *s)
{
	uint32_t slow = HAKIOS_IRQ_SLOW_MS;

	(void)PE_parse_boot_argn("irq_slow_ms", &slow, sizeof(slow));
	s->slow_ms = MIN(MAX(slow, 5u), 1000u);
	s->missed = 0;
	s->why = NULL;
	s->why_said = false;
	s->turn_seen = s->turn;
	s->rings_seen = s->n.rings;
	if (!s->listed) {
		struct hakios_irq_source *first;

		s->listed = true;
		s->since = mach_absolute_time();
		do {
			first = irq_sources;
			s->next = first;
		} while (!os_atomic_cmpxchg(&irq_sources, first, s, release));
	}
	(void)os_atomic_cmpxchg(&irq_next_line, 0ull, mach_absolute_time() + irq_mach(10000), relaxed);
	os_atomic_store(&s->live, 1u, release);
}

static void
irq_wake(struct hakios_irq_source *s)
{
	os_atomic_inc(&s->turn, release);
	thread_wakeup((event_t)(uintptr_t)&s->turn);
}

void
hakios_irq_source_stop(struct hakios_irq_source *s)
{
	if (os_atomic_xchg(&s->live, 0u, acq_rel) != 0) {
		irq_wake(s);
	}
}

void
hakios_irq_fall(struct hakios_irq_source *s, const char *why)
{
	if (s->live != 0) {
		s->why = why;           /* (said by its thread: this may be an interrupt) */
		hakios_irq_source_stop(s);
	}
}

void
hakios_irq_rang(struct hakios_irq_source *s)
{
	os_atomic_inc(&s->n.rings, relaxed);
	irq_wake(s);
}

void
hakios_irq_kick(struct hakios_irq_source *s)
{
	if (s->live != 0) {
		irq_wake(s);
	}
}

void
hakios_irq_looked(struct hakios_irq_source *s)
{
	if (s->listed) {
		s->n.by_poll++;
		irq_fall_said(s);
		irq_line();
	}
}

bool
hakios_irq_storms(struct hakios_irq_storm *storm)
{
	const uint64_t now = mach_absolute_time();

	if (storm->window == 0) {
		storm->window = irq_mach(HAKIOS_IRQ_STORM_MS);
	}
	if (storm->count == 0 || now - storm->start > storm->window) {
		storm->start = now;
		storm->count = 0;
	}
	return ++storm->count > HAKIOS_IRQ_STORM;
}

void
hakios_irq_wait(struct hakios_irq_source *s, uint32_t ms, bool (*work)(void))
{
	const bool slow = ms == 0 || ms >= s->slow_ms;
	uint32_t rings;

	if (os_atomic_load(&s->turn, acquire) == s->turn_seen) {
		assert_wait_timeout((event_t)(uintptr_t)&s->turn, THREAD_UNINT, slow ? s->slow_ms : ms, NSEC_PER_MSEC);
		if (os_atomic_load(&s->turn, acquire) == s->turn_seen) {
			(void)thread_block(THREAD_CONTINUE_NULL);
		} else {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
	}
	if (os_atomic_load(&s->turn, acquire) != s->turn_seen) {
		s->turn_seen = os_atomic_load(&s->turn, acquire);
		rings = s->n.rings;
		if (rings != s->rings_seen) {
			s->rings_seen = rings;
			s->missed = 0;          /* (a kick proves nothing about the interrupt) */
			s->n.by_ring++;
		} else {
			s->n.by_kick++;
		}
	} else if (!slow) {
		s->n.by_poll++;
	} else {
		s->n.by_slow++;
		if (work != NULL && work() && os_atomic_load(&s->turn, acquire) == s->turn_seen) {
			/* (work, and no ring for it even now) */
			s->n.misses++;
			if (++s->missed >= HAKIOS_IRQ_MISSES) {
				hakios_irq_fall(s, "three slow looks found work that no interrupt had told of, and no interrupt came between");
			}
		}
	}
	irq_fall_said(s);
	irq_line();
}

SYSCTL_DECL(_kern_hakios);              /* (the node: battery.c) */

static int
sysctl_irq_wakes SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[1200];
	size_t at = 0;

	text[0] = 0;
	for (struct hakios_irq_source *s = irq_sources; s != NULL && at < sizeof(text) - 1; s = s->next) {
		struct hakios_irq_counts n = irq_counts(s);
		char rates[160];
		int length;

		(void)irq_rates(rates, sizeof(rates), &n, irq_ms_since(s->since));
		length = snprintf(text + at, sizeof(text) - at, "%s: %s; %u missed; %s\n", s->name, rates, n.misses,
		    s->live ? "on the interrupt" : s->why != NULL ? s->why : "stopped");
		at += length > 0 ? MIN((size_t)length, sizeof(text) - at - 1) : 0;
	}
	return SYSCTL_OUT(req, text, at + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, irq_wakes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_irq_wakes, "A",
    "the threads that sleep until an interrupt (irq_ipcc=1, wifi_irq=1): how often each is woken, and by what");
