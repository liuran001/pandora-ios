/*
 * The clocks' choice while nobody touches the screen (scmi_perf.c the cores', adreno_gen8.c the GPU's). Plain C, no hardware:
 * workbench/gov_ease_test.c compiles it as it is.
 *
 * (pandora, 2026-12-22, heat) An app that only animates itself -- Weather's sky, 120 frames a second -- kept the main cores at 3.03 GHz
 * with 12-43 % to do and the GPU at 726-1050 MHz with 37 %. The reasons are the governors' own: any core 60 % busy for one look of
 * 20 ms sends its group to the top and only 100 ms without that brings it down, so a load that would be at home at 1.6 GHz never sees
 * it; and the GPU is held where the busiest 16 ms of the last 200 would have been half idle. By the firmware's own figures a cycle of
 * the main cores costs 1.55 times as much at 3.03 GHz as at 1.9. That haste is worth its heat when a finger waits for the
 * picture, not when none does.
 *
 * So, untouched for EASE_TOUCH_MS (a page thrown has come to rest by then): the speed at which the work would have taken EASE_LOAD
 * percent of the time, a core that had no pause at all sent up in two looks rather than one, the GPU's load taken over EASE_LOOKS
 * looks and its frame allowed EASE_FRAME_US. A finger or a button: everything as before from the next look on.
 */
#ifndef BOARD_GOV_EASE_H
#define BOARD_GOV_EASE_H

#define EASE_TOUCH_MS   3000
#define EASE_LOAD       70
#define EASE_FULL       90              /* percent: how much there was to do is not known, only that it was more */
#define EASE_LOOKS      8
#define EASE_FRAME_US   6000            /* of a frame's 8333 at 120 Hz */

/* mode: 0 never, 1 while untouched, 2 always; since_ms: since the last touch */
static inline bool
ease_now(uint32_t mode, uint64_t since_ms)
{
	return mode == 2 || (mode == 1 && since_ms >= EASE_TOUCH_MS);
}

/* the cores: the kHz to look for, given their speed and the busiest one's share; UINT32_MAX: the most there is */
static inline uint32_t
ease_cpu_khz(uint32_t khz, uint32_t busy, uint32_t *full)
{
	const uint32_t need = (uint32_t)((uint64_t)khz * MIN(busy, 100) / EASE_LOAD);

	if (busy < EASE_FULL) {
		*full = 0;
		return need;
	}
	return ++*full >= 2 ? UINT32_MAX : MAX(need, khz + khz / 4 * 3);
}

/* the GPU's last looks: the time, and the work in cycles (MHz times microseconds: right across a change of speed) */
struct ease_gpu {
	uint64_t us[EASE_LOOKS], cycles[EASE_LOOKS];
	uint32_t at;
};

/* one look; the MHz to look for, UINT32_MAX: the most there is */
static inline uint32_t
ease_gpu_mhz(struct ease_gpu *g, uint32_t mhz, uint64_t us, uint64_t took, uint64_t longest_us, uint32_t frame_us)
{
	uint64_t all_us = 0, all_cycles = 0, need, frame;

	g->us[g->at] = us;
	g->cycles[g->at] = mhz * MIN(took, us);
	g->at = (g->at + 1) % EASE_LOOKS;
	if (us == 0 || took * 100 >= us * EASE_FULL) {
		return UINT32_MAX;
	}
	for (unsigned i = 0; i < EASE_LOOKS; i++) {
		all_us += g->us[i];
		all_cycles += g->cycles[i];
	}
	need = all_cycles * 100 / (all_us * EASE_LOAD);
	frame_us = MAX(frame_us, EASE_FRAME_US);
	frame = longest_us > frame_us ? mhz * longest_us / frame_us : 0;
	return (uint32_t)MIN(MAX(need, frame), 100000);
}

#endif /* BOARD_GOV_EASE_H */
