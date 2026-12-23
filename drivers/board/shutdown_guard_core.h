/*
 * Shutdown / power-off hang guard state machine (pure C, shared with workbench/shutdown_guard_test.c).
 *
 * Ported from:
 *   - zhangxucheng018/UniXNU-iceland (ed9dc17) patches/xnu-12377/iceland-shutdown-watchdog.patch &
 *     package/power/IcelandPlatformPower.cpp:114-184 (willshutdown watchdog + 12 s failsafe + 5 s swapfile wait bound);
 *   - GIT-LINCC/nx789j-hakios-ios26 (2399474) patches/xnu-12377/shutdown-poweroff-t109.patch,
 *     shutdown-fast-t111.patch, shutdown-fast-t112.patch (bounded PM quiesce + reboot_kernel milestones).
 *
 * Behind boot-arg shutdown_guard=1 (default 0: off).
 */
#ifndef HAKIOS_SHUTDOWN_GUARD_CORE_H
#define HAKIOS_SHUTDOWN_GUARD_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define SHUTDOWN_GUARD_WILL_SEC         15u     /* kern.willshutdown=1 watchdog before forcing reboot_kernel(RB_HALT) */
#define SHUTDOWN_GUARD_FAILSAFE_SEC     12u     /* reboot_kernel failsafe before forcing loader_return */
#define SHUTDOWN_GUARD_SWAP_SEC         5u      /* bound on vm_swapfile_{create,gc}_thread_running wait */
#define SHUTDOWN_GUARD_QUIESCE_MS       2000u   /* bound on IOPMrootDomain gPMQuiesced wait */
#define SHUTDOWN_GUARD_WAITQUIET_SEC    3u      /* bound on IOService::waitQuiet during unmount */

/* loader_return_why values (arch/arm64/kernel/loader_return.c) */
#define SHUTDOWN_GUARD_WHY_HALT         3ull
#define SHUTDOWN_GUARD_WHY_REBOOT       4ull

enum shutdown_guard_action {
	SG_ACT_NONE = 0,
	SG_ACT_REBOOT_KERNEL_HALT = 1,
	SG_ACT_LOADER_RETURN = 2,
};

struct shutdown_guard_state {
	bool            enabled;
	bool            will_armed;
	bool            failsafe_armed;
	bool            is_halt;
	uint32_t        will_elapsed_sec;
	uint32_t        failsafe_elapsed_sec;
	uint64_t        loader_why;
};

static inline void
shutdown_guard_init_state(struct shutdown_guard_state *s, bool enabled)
{
	s->enabled = enabled;
	s->will_armed = false;
	s->failsafe_armed = false;
	s->is_halt = true;
	s->will_elapsed_sec = 0;
	s->failsafe_elapsed_sec = 0;
	s->loader_why = 0;
}

/* Returns true if this call newly armed the kern.willshutdown watchdog. */
static inline bool
shutdown_guard_on_willshutdown(struct shutdown_guard_state *s)
{
	if (!s->enabled || s->will_armed || s->failsafe_armed) {
		return false;
	}
	s->will_armed = true;
	s->will_elapsed_sec = 0;
	return true;
}

/* Returns true if this call newly armed the reboot_kernel failsafe (and disarmed willshutdown). */
static inline bool
shutdown_guard_on_reboot_enter(struct shutdown_guard_state *s, bool is_halt)
{
	if (!s->enabled || s->failsafe_armed) {
		return false;
	}
	s->failsafe_armed = true;
	s->is_halt = is_halt;
	s->failsafe_elapsed_sec = 0;
	s->loader_why = is_halt ? SHUTDOWN_GUARD_WHY_HALT : SHUTDOWN_GUARD_WHY_REBOOT;
	return true;
}

/* One 1-second tick of the willshutdown watchdog. */
static inline enum shutdown_guard_action
shutdown_guard_will_tick(struct shutdown_guard_state *s)
{
	if (!s->enabled || !s->will_armed || s->failsafe_armed) {
		return SG_ACT_NONE;
	}
	s->will_elapsed_sec++;
	if (s->will_elapsed_sec >= SHUTDOWN_GUARD_WILL_SEC) {
		return SG_ACT_REBOOT_KERNEL_HALT;
	}
	return SG_ACT_NONE;
}

/* One 1-second tick of the reboot_kernel failsafe watchdog. */
static inline enum shutdown_guard_action
shutdown_guard_failsafe_tick(struct shutdown_guard_state *s)
{
	if (!s->enabled || !s->failsafe_armed) {
		return SG_ACT_NONE;
	}
	s->failsafe_elapsed_sec++;
	if (s->failsafe_elapsed_sec >= SHUTDOWN_GUARD_FAILSAFE_SEC) {
		return SG_ACT_LOADER_RETURN;
	}
	return SG_ACT_NONE;
}

#endif /* HAKIOS_SHUTDOWN_GUARD_CORE_H */
