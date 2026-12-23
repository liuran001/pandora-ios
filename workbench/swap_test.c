/* SwapWait's bookkeeping (drivers/board/swap_core.h): what is asked while swaps come, are shown and are lost; and that "no" ends. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board/swap_core.h"

static int checks, failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; if (failures < 40) { printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } } while (0)

#define LIMIT   50
#define OWN     SWAP_WAIT_POLL
#define SHOWN   (SWAP_WAIT_POLL | SWAP_WAIT_SHOWN)
#define ALL     (SWAP_WAIT_POLL | SWAP_WAIT_ALL | SWAP_WAIT_SHOWN)

static enum swap_answer
ask(struct swap_book *b, uint32_t swap, uint32_t flags, uint64_t now)
{
	uint64_t until;

	return swap_ask(b, swap, flags, now, LIMIT, &until);
}

int
main(void)
{
	struct swap_book b;

	/* one after the other: a surface is free once the swap after its own is on the panel */
	memset(&b, 0, sizeof(b));
	CHECK(ask(&b, 0, ALL, 1) == SWAP_FREE && ask(&b, 7, SHOWN, 1) == SWAP_FREE && ask(&b, 7, OWN, 1) == SWAP_FREE && ask(&b, 0, OWN, 1) == SWAP_FREE,
	    "nothing there, yet busy");
	swap_given(&b, 10);
	CHECK(ask(&b, 10, SHOWN, 2) == SWAP_BUSY && ask(&b, 10, OWN, 2) == SWAP_BUSY && ask(&b, 0, ALL, 2) == SWAP_BUSY, "on its way");
	CHECK(ask(&b, 9, OWN, 2) == SWAP_FREE && ask(&b, 11, SHOWN, 2) == SWAP_FREE, "others");
	CHECK(ask(&b, 10, 4, 2) == SWAP_FREE && ask(&b, 10, SHOWN | 0x100, 2) == SWAP_FREE, "a flag not known: as before");
	swap_ended(&b, 10, SWAP_END_READ);
	CHECK(ask(&b, 10, SHOWN, 3) == SWAP_FREE && ask(&b, 0, ALL, 3) == SWAP_FREE, "shown");
	CHECK(ask(&b, 10, OWN, 3) == SWAP_BUSY, "read by the panel");
	swap_given(&b, 11);
	CHECK(ask(&b, 10, OWN, 4) == SWAP_BUSY && ask(&b, 11, SHOWN, 4) == SWAP_BUSY, "the next not there yet");
	swap_ended(&b, 11, SWAP_END_READ);
	CHECK(ask(&b, 10, OWN, 5) == SWAP_FREE && ask(&b, 11, OWN, 5) == SWAP_BUSY, "the next there");

	/* copied: free at once; kept: the surface is still the earlier swap's */
	swap_given(&b, 12);
	swap_ended(&b, 12, SWAP_END_COPIED);
	CHECK(ask(&b, 11, OWN, 6) == SWAP_FREE && ask(&b, 12, OWN, 6) == SWAP_FREE, "copied");
	swap_given(&b, 13);
	swap_ended(&b, 13, SWAP_END_READ);
	swap_given(&b, 14);
	swap_ended(&b, 14, SWAP_END_KEPT);
	CHECK(ask(&b, 13, OWN, 7) == SWAP_BUSY && ask(&b, 14, OWN, 7) == SWAP_FREE && ask(&b, 14, SHOWN, 7) == SWAP_FREE, "kept");

	/* lost: the picture before stays, the one after is still on its way */
	swap_given(&b, 15);
	swap_given(&b, 16);
	swap_ended(&b, 15, SWAP_END_LOST);
	CHECK(ask(&b, 15, SHOWN, 8) == SWAP_FREE && ask(&b, 13, OWN, 8) == SWAP_BUSY && ask(&b, 16, SHOWN, 8) == SWAP_BUSY, "lost");
	swap_given(&b, 17);
	swap_ended(&b, 17, SWAP_END_READ);
	CHECK(b.count == 0 && ask(&b, 16, SHOWN, 9) == SWAP_FREE, "one before a shown one is past");
	swap_ended(&b, 99, SWAP_END_LOST);
	CHECK(b.count == 0 && b.glass.swap == 17, "an end nobody began");

	/* "no" for LIMIT from the first question on, however often it is asked, then yes for good */
	CHECK(ask(&b, 17, OWN, 100) == SWAP_BUSY && ask(&b, 17, OWN, 149) == SWAP_BUSY && ask(&b, 17, OWN, 150) == SWAP_OVERDUE &&
	    ask(&b, 17, OWN, 5000) == SWAP_OVERDUE, "the panel's own");
	swap_given(&b, 18);
	CHECK(ask(&b, 18, SHOWN, 200) == SWAP_BUSY && ask(&b, 18, OWN, 249) == SWAP_BUSY && ask(&b, 18, SHOWN, 250) == SWAP_OVERDUE, "stuck");
	CHECK(ask(&b, 0, ALL, 250) == SWAP_BUSY && ask(&b, 0, ALL, 300) == SWAP_OVERDUE, "all");
	swap_ended(&b, 18, SWAP_END_READ);
	CHECK(ask(&b, 18, OWN, 400) == SWAP_BUSY && ask(&b, 0, ALL, 400) == SWAP_FREE, "the count starts again with another state");
	swap_given(&b, 19);
	CHECK(ask(&b, 0, ALL, 1000) == SWAP_BUSY, "all, again");

	/* at random: nothing past the book, and busy is only what is on its way or read */
	{
		uint32_t next = 100;

		memset(&b, 0, sizeof(b));
		srand(3);
		for (uint64_t now = 1; now < 300000; now++) {
			switch (rand() % 12) {
			case 0:
				swap_given(&b, next++);
				break;
			case 1:
				swap_ended(&b, next - 1 - (uint32_t)rand() % 10, (enum swap_end)(rand() % 4));
				break;
			default: {
				const unsigned kind = (unsigned)rand() % 2;
				const uint32_t swap = next - 1 - (uint32_t)rand() % 10;
				const unsigned count = b.count;
				const bool glass = b.glass.swap == swap;
				const enum swap_answer is = ask(&b, swap, kind ? SHOWN : OWN, now);
				bool flight = false;

				for (unsigned i = 0; i < count; i++) {
					flight |= b.flight[i].swap == swap;
				}
				CHECK(is == SWAP_FREE ? !flight && (kind || !glass) : flight || (!kind && glass), "%u: %d", swap, is);
			}
			}
			CHECK(b.count <= SWAP_BOOK, "%u", b.count);
		}
	}
	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}
