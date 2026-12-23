/*
 * Shutdown / power-off hang guard for ARM64 iOS on XNU-12377.
 *
 * Boot-arg shutdown_guard=1 (default 0: off): bounds unbounded shutdown waits (swapfile threads,
 * IOPMrootDomain PM quiesce, waitQuiet), logs reboot_kernel milestones, arms a 15 s watchdog on
 * kern.willshutdown=1 (if userland hangs on a black screen before calling reboot()), and arms a
 * 12 s failsafe on reboot_kernel() entry that hands off to loader_return() with halt/reboot reason.
 *
 * Ported from:
 *   - zhangxucheng018/UniXNU-iceland (ed9dc17) patches/xnu-12377/iceland-shutdown-watchdog.patch &
 *     package/power/IcelandPlatformPower.cpp:114-184;
 *   - GIT-LINCC/nx789j-hakios-ios26 (2399474) patches/xnu-12377/shutdown-poweroff-t109.patch,
 *     shutdown-fast-t111.patch, shutdown-fast-t112.patch.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/reboot.h>
#include <sys/systm.h>

#include "shutdown_guard_core.h"

extern void loader_log_putc(char c);
extern void loader_return(void);
extern uint64_t loader_return_why;
extern int reboot_kernel(int howto, char *message);

static void
sg_say(const char *format, ...) __printflike(1, 2);

static void
sg_say(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	(void)vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
}

static uint32_t sg_checked;
static uint32_t sg_enabled;
static volatile uint32_t sg_will_armed;
static volatile uint32_t sg_failsafe_armed;
static volatile uint32_t sg_is_halt = 1;

bool hakios_shutdown_guard_enabled(void);
bool
hakios_shutdown_guard_enabled(void)
{
	if (!__atomic_load_n(&sg_checked, __ATOMIC_ACQUIRE)) {
		uint32_t val = 0;

		(void)PE_parse_boot_argn("shutdown_guard", &val, sizeof(val));
		__atomic_store_n(&sg_enabled, val != 0 ? 1u : 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&sg_checked, 1u, __ATOMIC_RELEASE);
	}
	return __atomic_load_n(&sg_enabled, __ATOMIC_ACQUIRE) != 0;
}

void hakios_shutdown_log(const char *stage, int value);
void
hakios_shutdown_log(const char *stage, int value)
{
	uint64_t ns = 0;

	if (!hakios_shutdown_guard_enabled()) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	sg_say("shutdown_guard: %s (0x%x) at %llu ms\n", stage, (unsigned)value, (unsigned long long)(ns / NSEC_PER_MSEC));
}

static void
sg_failsafe_thread(void *arg, wait_result_t w __unused)
{
	const bool is_halt = ((uintptr_t)arg != 0);
	uint64_t why = is_halt ? SHUTDOWN_GUARD_WHY_HALT : SHUTDOWN_GUARD_WHY_REBOOT;

	thread_set_thread_name(current_thread(), "hakios shutdown failsafe");
	for (uint32_t i = 0; i < SHUTDOWN_GUARD_FAILSAFE_SEC; i++) {
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
	sg_say("shutdown_guard: failsafe fired after %u s (%s) -> loader_return(why=%llu)\n",
	    SHUTDOWN_GUARD_FAILSAFE_SEC, is_halt ? "poweroff" : "restart", (unsigned long long)why);
	loader_return_why = why;
	loader_return();
}

static void
sg_willshutdown_thread(void *arg __unused, wait_result_t w __unused)
{
	thread_set_thread_name(current_thread(), "hakios willshutdown watchdog");
	for (uint32_t i = 0; i < SHUTDOWN_GUARD_WILL_SEC; i++) {
		if (__atomic_load_n(&sg_failsafe_armed, __ATOMIC_ACQUIRE) != 0) {
			sg_say("shutdown_guard: willshutdown watchdog disarmed (reboot_kernel entered)\n");
			return;
		}
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
	if (__atomic_load_n(&sg_failsafe_armed, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	sg_say("shutdown_guard: willshutdown watchdog fired after %u s -> calling reboot_kernel(RB_HALT)\n",
	    SHUTDOWN_GUARD_WILL_SEC);
	(void)reboot_kernel(RB_HALT, (char *)"shutdown_guard willshutdown");
	/* If reboot_kernel returned (e.g. EBUSY), fall through directly to loader_return halt. */
	sg_say("shutdown_guard: reboot_kernel returned after willshutdown timeout -> loader_return(why=%llu)\n",
	    (unsigned long long)SHUTDOWN_GUARD_WHY_HALT);
	loader_return_why = SHUTDOWN_GUARD_WHY_HALT;
	loader_return();
}

void hakios_shutdown_willshutdown_arm(void);
void
hakios_shutdown_willshutdown_arm(void)
{
	thread_t th = THREAD_NULL;

	if (!hakios_shutdown_guard_enabled()) {
		return;
	}
	if (__atomic_load_n(&sg_failsafe_armed, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	if (__atomic_exchange_n(&sg_will_armed, 1u, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	sg_say("shutdown_guard: kern.willshutdown=1 armed %u s watchdog\n", SHUTDOWN_GUARD_WILL_SEC);
	if (kernel_thread_start(sg_willshutdown_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

void hakios_shutdown_arm(int is_halt);
void
hakios_shutdown_arm(int is_halt)
{
	thread_t th = THREAD_NULL;

	if (!hakios_shutdown_guard_enabled()) {
		return;
	}
	__atomic_store_n(&sg_is_halt, is_halt ? 1u : 0u, __ATOMIC_RELEASE);
	if (__atomic_exchange_n(&sg_failsafe_armed, 1u, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	sg_say("shutdown_guard: armed %u s failsafe (%s)\n", SHUTDOWN_GUARD_FAILSAFE_SEC,
	    is_halt ? "poweroff" : "restart");
	if (kernel_thread_start(sg_failsafe_thread, (void *)(uintptr_t)(is_halt ? 1u : 0u), &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
