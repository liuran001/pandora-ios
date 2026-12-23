/* external/turnip/test/split_test.c: where a queue submission of many buffers is cut for the kernel (tu_darwin_split.h, tu_gen8=16).
 *   cc -I$MESA/src/freedreno/vulkan split_test.c -o split_test && ./split_test */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tu_darwin_split.h"

int
main(void)
{
	uint8_t starts[2000];
	unsigned cut_inside_before = 0;

	srand(1);
	for (int round = 0; round < 20000; round++) {
		unsigned total = 1 + rand() % 1999, longest = 1 + rand() % 300;
		memset(starts, 0, sizeof(starts));
		for (unsigned at = 0; at < total; at += 1 + rand() % longest) starts[at] = 1;
		for (int whole = 0; whole < 2; whole++) {
			for (unsigned at = 0, count; at < total; at += count) {
				bool inside;
				count = tu_darwin_split(starts, at, total, 128, whole, &inside);
				assert(count >= 1 && count <= 128 && at + count <= total);
				if (!whole) {           /* as before: every 128 */
					assert(count == (total - at < 128 ? total - at : 128));
				}
				bool goes_on = at + count < total && !starts[at + count];
				assert(inside == goes_on);
				if (whole && inside) {  /* only where the 128 hold no other beginning */
					for (unsigned i = 1; i < 128; i++) assert(!starts[at + i]);
				}
				cut_inside_before += !whole && inside;
			}
		}
	}
	assert(cut_inside_before > 0);
	printf("split: PASS (cut every 128, %u submissions ended inside a command buffer)\n", cut_inside_before);
	return 0;
}
