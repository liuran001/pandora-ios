/*
 * Which swaps are on their way to the panel and which one it reads (boot-arg fb_swapwait=1), for answering SwapWait truthfully:
 * the bookkeeping alone, nothing of the kernel's: workbench/swap_test.c compiles the same file. Used by
 * iokit/MiniIOMobileFramebuffer.cpp, under its fSwapLock.
 *
 * CoreAnimation takes turns with a few surfaces and asks here (IOMobileFramebuffer selector 6) which one it may draw into. The
 * number and the flags say what about, as iOS 27's (24A437) QuartzCore uses them:
 *   SWAP_WAIT_SHOWN    the swap is on the panel, so the surface of the one before it is free
 *   neither bit        the swap has been on the panel and is gone again: its own surface is free
 *   SWAP_WAIT_ALL      no swap is on its way any more (the number is 0)
 * With SWAP_WAIT_POLL it wants an answer at once, kIOReturnBusy for no.
 *
 * What the flags mean and the way of keeping count are from HackiOS for the Redmi K90 Pro Max (iola1999/hackios-xnu-kernel, commit
 * 8df78e8, xnu/files/iokit/Kernel/MiniFramebufferPacing.inc swapEnded()/swapWait()). Other than there no question is answered with
 * "no" for longer than a limit, polled ones too: from then on it is yes, as it always was without this. A mistake here costs a
 * torn picture, never the screen.
 */
#ifndef _HAKIOS_SWAP_CORE_H
#define _HAKIOS_SWAP_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define SWAP_WAIT_SHOWN         0x1u
#define SWAP_WAIT_ALL           0x2u
#define SWAP_WAIT_POLL          0x80000000u
#define SWAP_WAIT_KNOWN         (SWAP_WAIT_SHOWN | SWAP_WAIT_ALL | SWAP_WAIT_POLL)

#define SWAP_BOOK               8               /* swaps on their way at most; two are, really */

enum swap_end {
	SWAP_END_LOST,                      /* given up, never shown */
	SWAP_END_COPIED,                    /* on the panel, by a copy: its surfaces are read no more */
	SWAP_END_READ,                      /* on the panel, which reads its surface until another is there */
	SWAP_END_KEPT                       /* on the panel, with the surface of the swap before (it gave none of its own) */
};

enum swap_answer {
	SWAP_FREE,
	SWAP_BUSY,
	SWAP_OVERDUE                    /* "no" for as long as the limit: to be answered as if free */
};

struct swap_asked {
	uint32_t        swap;
	uint64_t        since;          /* when it was first asked about in vain; 0: not yet */
};

struct swap_book {
	struct swap_asked flight[SWAP_BOOK];    /* the oldest first */
	unsigned        count;
	struct swap_asked glass;                /* the swap whose surface the panel reads; 0: none */
	uint64_t        all_since;
};

/* a swap is handed over */
static inline void
swap_given(struct swap_book *b, uint32_t swap)
{
	if (b->count == SWAP_BOOK) {
		memmove(&b->flight[0], &b->flight[1], (SWAP_BOOK - 1) * sizeof(b->flight[0]));
		b->count--;
	}
	b->flight[b->count].swap = swap;
	b->flight[b->count].since = 0;
	b->count++;
}

/* ... and is done with. Those before it are past too, once it is on the panel. */
static inline void
swap_ended(struct swap_book *b, uint32_t swap, enum swap_end how)
{
	for (unsigned i = 0; i < b->count; i++) {
		if (b->flight[i].swap == swap) {
			const unsigned first = how != SWAP_END_LOST ? 0 : i, gone = i + 1 - first;

			memmove(&b->flight[first], &b->flight[i + 1], (b->count - (i + 1)) * sizeof(b->flight[0]));
			b->count -= gone;
			break;
		}
	}
	if (how == SWAP_END_COPIED || how == SWAP_END_READ) {
		b->glass.swap = how == SWAP_END_READ ? swap : 0;
		b->glass.since = 0;
	}
}

/* An answer to a question about SWAP at NOW. *UNTIL (SWAP_BUSY): when the limit is reached. */
static inline enum swap_answer
swap_ask(struct swap_book *b, uint32_t swap, uint32_t flags, uint64_t now, uint64_t limit, uint64_t *until)
{
	uint64_t *since = NULL;

	*until = now;
	if ((flags & ~SWAP_WAIT_KNOWN) != 0) {
		return SWAP_FREE;               /* (something else is asked: as before) */
	}
	if (flags & SWAP_WAIT_ALL) {
		if (b->count == 0) {
			b->all_since = 0;
			return SWAP_FREE;
		}
		since = &b->all_since;
	} else {
		for (unsigned i = 0; i < b->count && since == NULL; i++) {
			if (b->flight[i].swap == swap) {
				since = &b->flight[i].since;
			}
		}
		if (since == NULL && !(flags & SWAP_WAIT_SHOWN) && swap != 0 && b->glass.swap == swap) {
			since = &b->glass.since;
		}
		if (since == NULL) {
			return SWAP_FREE;       /* (one nobody handed over is not waited for either) */
		}
	}
	if (*since == 0 || *since > now) {
		*since = now != 0 ? now : 1;
	}
	*until = *since + limit;
	return now >= *until ? SWAP_OVERDUE : SWAP_BUSY;
}

#endif /* _HAKIOS_SWAP_CORE_H */
