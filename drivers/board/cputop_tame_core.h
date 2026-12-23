/*
 * Runaway process CPU taming core logic (pure C, shared with workbench/cputop_tame_test.c).
 *
 * Ported from mzakamin-hub/UniXNU-iceland (a059578) drivers/xnu/bsd/dev/hakios_iceland_cpu.c:83-173,
 * originally adapted from aTechGeekDev/ios-apollo (c0b4400, MIT) xnu/patches/0160-apollo-cpu-budget-touch-boost.patch.
 *
 * Behind boot-arg cputop_tame=1 (default 0: off). When enabled, any non-exempt process whose CPU usage
 * exceeds `pct`% (default 35%) of one CPU for `windows` consecutive cputop windows (default 4) is marked
 * to be throttled to `hold`% (default 10%) via proc_set_task_ruse_cpu(TASK_POLICY_RESOURCE_ATTRIBUTE_THROTTLE).
 *
 * NOT for daily use yet (2026-12-23): a process once held stays held, and nothing tells an app in front (a game, a page of
 * Safari's) from a runaway one. It needs the foreground state, and a release, first.
 */
#ifndef HAKIOS_CPUTOP_TAME_CORE_H
#define HAKIOS_CPUTOP_TAME_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define CPUTOP_TAME_DEFAULT_PCT         35u
#define CPUTOP_TAME_DEFAULT_WINDOWS     4u
#define CPUTOP_TAME_DEFAULT_HOLD        10u

enum cputop_tame_decision {
	TAME_NONE = 0,
	TAME_EXEMPT_LOG = 1,            /* exempt process hit threshold for the first time: log only */
	TAME_THROTTLE = 2,              /* non-exempt process hit threshold: apply CPU throttle */
};

struct cputop_tame_cfg {
	bool            enabled;
	uint32_t        pct;            /* % of one CPU (clamped 10..100) */
	uint32_t        windows;        /* consecutive windows (clamped 1..20) */
	uint32_t        hold;           /* throttle cap % (clamped 5..50) */
};

static inline void
cputop_tame_cfg_clamp(struct cputop_tame_cfg *cfg)
{
	if (cfg->pct < 10u) {
		cfg->pct = 10u;
	} else if (cfg->pct > 100u) {
		cfg->pct = 100u;
	}
	if (cfg->windows < 1u) {
		cfg->windows = 1u;
	} else if (cfg->windows > 20u) {
		cfg->windows = 20u;
	}
	if (cfg->hold < 5u) {
		cfg->hold = 5u;
	} else if (cfg->hold > 50u) {
		cfg->hold = 50u;
	}
}

static inline bool
cputop_tame_is_exempt(const char *name)
{
	static const char *const exempt[] = {
		"kernel_task", "launchd", "launchd.ios", "backboardd", "SpringBoard", "SBRendererService",
		"iconservicesagent", "PosterBoard", "mediaserverd", "audiomxd", "bluetoothd", "BlueTool",
		"wifid", "configd", "logd", "watchdogd", "runningboardd", "UserEventAgent", "securityd",
		"keybagd", "init", "WindowServer", "CommCenter", "reard",
	};

	if (name == NULL || name[0] == '\0') {
		return true;
	}
	for (size_t i = 0; i < sizeof(exempt) / sizeof(exempt[0]); i++) {
		if (strcmp(name, exempt[i]) == 0) {
			return true;
		}
	}
	return false;
}

/*
 * Advance one process's consecutive-over-threshold state for a window of length `span_abs`
 * where the process consumed `took_abs` of CPU time (both in the same ticks/ns unit).
 * `had_prev` must be true (first sighting of a PID is not judged).
 * Updates `*over` and `*held` and returns what action the caller should take.
 */
static inline enum cputop_tame_decision
cputop_tame_step(const struct cputop_tame_cfg *cfg, const char *name, bool had_prev,
    uint64_t took_abs, uint64_t span_abs, uint8_t *over, uint8_t *held, uint32_t *pct_out)
{
	uint64_t pct = 0;

	if (!cfg->enabled || !had_prev || span_abs == 0) {
		*over = 0;
		if (pct_out != NULL) {
			*pct_out = 0;
		}
		return TAME_NONE;
	}
	/* No 128-bit division: the kernel has no __udivti3. No overflow either, however long the window. */
	pct = span_abs >= 10000u ? took_abs / (span_abs / 100u) : took_abs * 100u / span_abs;
	if (pct_out != NULL) {
		*pct_out = pct > 1000u ? 1000u : (uint32_t)pct;
	}
	if ((__uint128_t)took_abs * 100u > (__uint128_t)span_abs * cfg->pct) {
		*over = *over < 250u ? (uint8_t)(*over + 1u) : 250u;
	} else {
		*over = 0;
	}
	if (*held == 0 && *over >= cfg->windows) {
		if (cputop_tame_is_exempt(name)) {
			return *over == cfg->windows ? TAME_EXEMPT_LOG : TAME_NONE;
		}
		*held = 1;
		return TAME_THROTTLE;
	}
	return TAME_NONE;
}

#endif /* HAKIOS_CPUTOP_TAME_CORE_H */
