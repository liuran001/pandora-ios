/*
 * The clocks' choice while nobody touches the screen (drivers/board/gov_ease.h), compiled as it is, with a model of a load: so many cycles
 * a frame, 120 frames a second, looked at as the two governors look. The speeds are the phone's own tables.
 *
 *   gov_ease_test SCENARIO      one scenario a process
 */
#include "fakekernel.h"
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#include "board/gov_ease.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static const uint32_t cpu[] = { 1113600, 1267200, 1459200, 1670400, 1881600, 2112000, 2361600, 2611200, 2841600, 3033600 };
static const uint32_t gpu[] = { 422, 500, 578, 646, 726, 826, 902, 967, 1050 };
#define COUNT(a) (sizeof(a) / sizeof(a[0]))

/* the lowest of a table at or over what is asked, its last when none is */
static uint32_t
over(const uint32_t *table, size_t n, uint32_t want)
{
	for (size_t i = 0; i < n; i++) {
		if (table[i] >= want) {
			return table[i];
		}
	}
	return table[n - 1];
}

static void
when(void)
{
	CHECK(!ease_now(0, 0) && !ease_now(0, 1u << 30), "never without the boot-arg");
	CHECK(!ease_now(1, 0) && !ease_now(1, EASE_TOUCH_MS - 1), "not while it is touched, nor soon after");
	CHECK(ease_now(1, EASE_TOUCH_MS), "after it");
	CHECK(ease_now(2, 0), "2: always");
}

/* a core with 1.06 GHz of work, 2 or 3 frames in a look of 20 ms: settles far under the top, and covers it */
static void
cpu_ambient(void)
{
	uint32_t at = cpu[COUNT(cpu) - 1], full = 0, down = 0, most = 0, high = 0, busiest = 0;

	for (unsigned look = 0; look < 500; look++) {
		const uint64_t work = 1060000ull * (look % 5 < 2 ? 125 : 83) / 100;      /* kHz over the look */
		const uint32_t busy = (uint32_t)MIN(100, work * 100 / at), want = over(cpu, COUNT(cpu), ease_cpu_khz(at, busy, &full));

		if (want >= at) {
			at = want;
			down = most = 0;
		} else {
			most = MAX(most, want);
			if (++down >= 5) {
				at = most;
				down = most = 0;
			}
		}
		if (look > 50) {
			high = MAX(high, at);
			busiest = MAX(busiest, busy);
		}
	}
	CHECK(high <= 2112000, "settled at %u kHz at most", high);
	CHECK(busiest < EASE_FULL, "%u percent busy at worst", busiest);
}

/* a burst: to the top within two looks from anywhere, the first already most of the way */
static void
cpu_burst(void)
{
	for (unsigned i = 0; i < COUNT(cpu); i++) {
		uint32_t full = 0, first = ease_cpu_khz(cpu[i], 100, &full);

		CHECK(first >= cpu[i] / 4 * 7 && first != UINT32_MAX, "%u", first);
		CHECK(ease_cpu_khz(cpu[i], 95, &full) == UINT32_MAX, "the second look");
		(void)ease_cpu_khz(cpu[i], 50, &full);
		CHECK(ease_cpu_khz(cpu[i], 100, &full) != UINT32_MAX, "two in a row, not two");
	}
	{
		uint32_t full = 0;

		CHECK(ease_cpu_khz(4608000, 100, &full) > 4608000 && ease_cpu_khz(0, 0, &full) == 0, "no wrap, no trouble at 0");
	}
}

/* frames of `cycles` (MHz times us) in looks of 16 ms: the speed they settle at, and the longest frame there */
static uint32_t
gpu_settles(uint64_t cycles, uint32_t frame_us, uint64_t *frame)
{
	struct ease_gpu g = { { 0 }, { 0 }, 0 };
	uint32_t at = 902, down = 0, most = 0, last = 0;

	for (unsigned look = 0; look < 300; look++) {
		const unsigned frames = look % 13 == 0 ? 1 : 2;                 /* 1.92 a look */
		const uint64_t took = MIN(16000, frames * cycles / at);
		const uint32_t want = over(gpu, COUNT(gpu), ease_gpu_mhz(&g, at, 16000, took, cycles / at, frame_us));

		if (want >= at) {
			at = want;
			down = most = 0;
		} else {
			most = MAX(most, want);
			if (++down >= 13) {
				at = most;
				down = most = 0;
			}
		}
		last = look > 100 ? MAX(last, at) : 0;
	}
	*frame = cycles / last;
	return last;
}

static void
gpu_ambient(void)
{
	uint64_t frame;
	uint32_t mhz = gpu_settles(3200 * 850, 4000, &frame);           /* Weather's */

	CHECK(mhz <= 578 && frame <= EASE_FRAME_US, "%u MHz, %llu us a frame", mhz, (unsigned long long)frame);
}

static void
gpu_heavy(void)
{
	struct ease_gpu g = { { 0 }, { 0 }, 0 };
	uint64_t frame;

	CHECK(ease_gpu_mhz(&g, 422, 16000, 15000, 7000, 4000) == UINT32_MAX, "all of a look: the top, whatever the looks before were");
	CHECK(gpu_settles(6000 * 1050, 4000, &frame) == 1050, "frames of 6 ms at the top stay there");
	CHECK(ease_gpu_mhz(&g, 422, 0, 0, 0, 4000) == UINT32_MAX, "a look of no time divides by nothing");
}

/* one long frame among short ones counts, and a warm phone's longer allowance is kept */
static void
gpu_frame(void)
{
	struct ease_gpu g = { { 0 }, { 0 }, 0 };

	CHECK(ease_gpu_mhz(&g, 500, 16000, 9000, 9000, 4000) == 750, "9 ms at 500 is 6 ms at 750");
	CHECK(ease_gpu_mhz(&g, 500, 16000, 1000, 7000, 8000) < 500, "within 8 ms");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenario[] = {
		{ "when", when }, { "cpu_ambient", cpu_ambient }, { "cpu_burst", cpu_burst }, { "gpu_ambient", gpu_ambient },
		{ "gpu_heavy", gpu_heavy }, { "gpu_frame", gpu_frame },
	};

	for (unsigned i = 0; i < sizeof(scenario) / sizeof(scenario[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenario[i].name);
		} else if (strcmp(argv[1], scenario[i].name) == 0) {
			scenario[i].run();
			printf("%s: %s\n", scenario[i].name, failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc >= 2;
}
