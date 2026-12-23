/*
 * A driver's thread that sleeps until its interrupt, in the place of one that looks every few milliseconds.
 *
 * The thread waits in hakios_irq_wait(); the interrupt's handler calls hakios_irq_rang(). What the interrupt is worth is
 * never taken for granted: the wait ends after slow_ms anyway (the slow look), and when slow looks find work that no
 * interrupt told of, three times without a ring between, the source falls back to looking for good, as if there were no interrupt
 * (hakios_irq_live() is false from then on, and the driver does what it did before). A line that storms falls back as well.
 *
 * Order: a ring that comes between two waits ends the next one at once; so the thread empties its queue after every return, and
 * no ring is lost. One thread waits on a source at a time.
 *
 * The guards' numbers and the idea of the missed interrupt are UniXNU-xiaomipad8pro's (lenzhang, 5ba8df8, docs/power-irq.md),
 * by way of UniXNU-iceland (mzakamin-hub, a059578, drivers/xnu/bsd/dev/hakios_iceland_ipcc.c and osfmk/arm64/iceirq.c),
 * where they run on an SM8850. BSD-2-Clause-Patent; the code here is our own.
 */
#ifndef HAKIOS_IRQ_WAIT_H
#define HAKIOS_IRQ_WAIT_H

#include <stdbool.h>
#include <stdint.h>

#define HAKIOS_IRQ_SLOW_MS      50u     /* the slow look, unless irq_slow_ms= says otherwise (5 to 1000) */
#define HAKIOS_IRQ_MISSES       3u      /* slow looks that find work nobody rang for, with no ring between */
#define HAKIOS_IRQ_STORM        2000u   /* interrupts ... */
#define HAKIOS_IRQ_STORM_MS     100u    /* ... in this time are a storm */

struct hakios_irq_counts {
	uint32_t rings;                 /* interrupts that were this source's */
	uint32_t by_ring, by_kick, by_slow, by_poll;    /* the thread's wakes: a ring, one of ours, the slow look, a short look */
	uint32_t misses;
};

struct hakios_irq_source {
	const char *name;               /* the driver's: who rings */
	/* the rest is irq_wait.c's */
	volatile uint32_t turn;         /* moves on with every ring and kick; also the event slept on */
	volatile uint32_t live;
	uint32_t turn_seen, rings_seen, missed;
	uint32_t slow_ms;
	const char *volatile why;       /* it fell back */
	bool why_said;
	uint64_t since;                 /* mach time */
	volatile struct hakios_irq_counts n;
	struct hakios_irq_counts said;  /* at the last line about it */
	struct hakios_irq_source *next;
	bool listed;
};

struct hakios_irq_storm {
	uint64_t window, start;
	uint32_t count;
};

void hakios_irq_source_start(struct hakios_irq_source *s);              /* its interrupt is on: the thread may sleep */
void hakios_irq_source_stop(struct hakios_irq_source *s);               /* ... is off again, as it should be */
void hakios_irq_fall(struct hakios_irq_source *s, const char *why);     /* back to looking, for good; any context */
void hakios_irq_rang(struct hakios_irq_source *s);                      /* interrupt context */
void hakios_irq_kick(struct hakios_irq_source *s);                      /* any context: the thread has something to do */
/*
 * The thread's sleep: until a ring, a kick, or ms (0: the slow look's time). work: is there anything to do that nobody rang
 * for? Asked after a slow look only; may be NULL.
 */
void hakios_irq_wait(struct hakios_irq_source *s, uint32_t ms, bool (*work)(void));
void hakios_irq_looked(struct hakios_irq_source *s);                    /* the driver's own look went by, after a fall */
bool hakios_irq_storms(struct hakios_irq_storm *storm);                 /* called for each interrupt of a line; interrupt context */

static inline bool
hakios_irq_live(const struct hakios_irq_source *s)
{
	return s->live != 0;
}

#endif /* HAKIOS_IRQ_WAIT_H */
