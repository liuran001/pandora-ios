/*
 * Host test for drivers/board/cputop_tame_core.h: verifies OFF-by-default behavior,
 * consecutive-window hysteresis, reset on quiet window, exempt list protection,
 * one-shot throttling, and parameter clamping.
 */
#include <stdio.h>
#include <stdlib.h>

#include "board/cputop_tame_core.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

int
main(void)
{
	struct cputop_tame_cfg cfg = {
		.enabled = false,
		.pct = CPUTOP_TAME_DEFAULT_PCT,
		.windows = CPUTOP_TAME_DEFAULT_WINDOWS,
		.hold = CPUTOP_TAME_DEFAULT_HOLD,
	};
	uint8_t over = 0, held = 0;
	uint32_t pct = 0;

	/* Disabled by default: never triggers */
	for (unsigned i = 0; i < 10; i++) {
		CHECK(cputop_tame_step(&cfg, "photoanalysisd", true, 900, 1000, &over, &held, &pct) == TAME_NONE,
		    "disabled must not trigger");
	}
	CHECK(over == 0 && held == 0, "disabled keeps counters zero");

	/* Parameter clamping */
	cfg.enabled = true;
	cfg.pct = 2;
	cfg.windows = 0;
	cfg.hold = 99;
	cputop_tame_cfg_clamp(&cfg);
	CHECK(cfg.pct == 10 && cfg.windows == 1 && cfg.hold == 50, "clamped: %u/%u/%u", cfg.pct, cfg.windows, cfg.hold);

	/* Standard defaults: 35% x 4 windows -> throttle */
	cfg.pct = CPUTOP_TAME_DEFAULT_PCT;
	cfg.windows = CPUTOP_TAME_DEFAULT_WINDOWS;
	cfg.hold = CPUTOP_TAME_DEFAULT_HOLD;

	/* First sighting (had_prev=false) ignored */
	over = held = 0;
	CHECK(cputop_tame_step(&cfg, "photoanalysisd", false, 800, 1000, &over, &held, &pct) == TAME_NONE,
	    "first sighting ignored");

	/* 3 busy windows then 1 quiet window resets consecutive counter */
	for (unsigned i = 0; i < 3; i++) {
		CHECK(cputop_tame_step(&cfg, "photoanalysisd", true, 500, 1000, &over, &held, &pct) == TAME_NONE,
		    "window %u below threshold", i + 1);
	}
	CHECK(over == 3 && pct == 50, "over=3 pct=50 (got %u/%u)", over, pct);
	CHECK(cputop_tame_step(&cfg, "photoanalysisd", true, 350, 1000, &over, &held, &pct) == TAME_NONE,
	    "exactly 35%% does not exceed 35%%");
	CHECK(over == 0, "quiet window resets over (%u)", over);

	/* 4 consecutive windows above 35% -> TAME_THROTTLE once */
	for (unsigned i = 0; i < 3; i++) {
		CHECK(cputop_tame_step(&cfg, "photoanalysisd", true, 400, 1000, &over, &held, &pct) == TAME_NONE,
		    "window %u", i + 1);
	}
	CHECK(cputop_tame_step(&cfg, "photoanalysisd", true, 400, 1000, &over, &held, &pct) == TAME_THROTTLE,
	    "4th window triggers throttle");
	CHECK(held == 1 && over == 4 && pct == 40, "held=1 over=4 pct=40");
	CHECK(cputop_tame_step(&cfg, "photoanalysisd", true, 900, 1000, &over, &held, &pct) == TAME_NONE,
	    "already held does not re-trigger");

	/* Exempt processes log once and are never throttled */
	over = held = 0;
	for (unsigned i = 0; i < 3; i++) {
		CHECK(cputop_tame_step(&cfg, "SpringBoard", true, 800, 1000, &over, &held, &pct) == TAME_NONE,
		    "exempt window %u", i + 1);
	}
	CHECK(cputop_tame_step(&cfg, "SpringBoard", true, 800, 1000, &over, &held, &pct) == TAME_EXEMPT_LOG,
	    "exempt logs once on threshold");
	CHECK(held == 0, "exempt is never held");
	CHECK(cputop_tame_step(&cfg, "SpringBoard", true, 800, 1000, &over, &held, &pct) == TAME_NONE,
	    "exempt does not spam logs");
	CHECK(cputop_tame_is_exempt("backboardd") && cputop_tame_is_exempt("CommCenter") &&
	    cputop_tame_is_exempt("reard") && !cputop_tame_is_exempt("Spotlight"),
	    "exempt table sanity");

	/* Large 64-bit tick values do not overflow */
	over = held = 0;
	cfg.windows = 1;
	CHECK(cputop_tame_step(&cfg, "duetexpertd", true, 100000000000000000ull, 200000000000000000ull, &over, &held, &pct) ==
	    TAME_THROTTLE && pct == 50, "large values handled without overflow (pct=%u)", pct);

	if (failures == 0) {
		printf("cputop_tame_test: ok\n");
	}
	return failures ? 1 : 0;
}
