/*
 * Host test for drivers/board/shutdown_guard_core.h: verifies OFF-by-default behavior,
 * kern.willshutdown=1 watchdog expiry, disarming when reboot_kernel enters, idempotency,
 * and halt vs reboot loader_return_why selection.
 */
#include <stdio.h>
#include <stdlib.h>

#include "board/shutdown_guard_core.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

int
main(void)
{
	struct shutdown_guard_state s;

	/* Disabled by default: nothing arms or fires */
	shutdown_guard_init_state(&s, false);
	CHECK(!shutdown_guard_on_willshutdown(&s), "disabled: willshutdown does not arm");
	CHECK(!shutdown_guard_on_reboot_enter(&s, true), "disabled: reboot_enter does not arm");
	for (unsigned i = 0; i < 30; i++) {
		CHECK(shutdown_guard_will_tick(&s) == SG_ACT_NONE, "disabled: will_tick inert");
		CHECK(shutdown_guard_failsafe_tick(&s) == SG_ACT_NONE, "disabled: failsafe_tick inert");
	}

	/* Enabled: kern.willshutdown=1 hangs for 15 s -> fires RB_HALT */
	shutdown_guard_init_state(&s, true);
	CHECK(shutdown_guard_on_willshutdown(&s), "willshutdown arms once");
	CHECK(!shutdown_guard_on_willshutdown(&s), "willshutdown is idempotent");
	for (unsigned i = 1; i < SHUTDOWN_GUARD_WILL_SEC; i++) {
		CHECK(shutdown_guard_will_tick(&s) == SG_ACT_NONE, "does not fire early at %u s", i);
	}
	CHECK(shutdown_guard_will_tick(&s) == SG_ACT_REBOOT_KERNEL_HALT, "fires RB_HALT at %u s", SHUTDOWN_GUARD_WILL_SEC);

	/* Enabled: normal shutdown enters reboot_kernel at 4 s -> disarms willshutdown, arms 12 s halt failsafe */
	shutdown_guard_init_state(&s, true);
	CHECK(shutdown_guard_on_willshutdown(&s), "willshutdown armed");
	for (unsigned i = 0; i < 4; i++) {
		CHECK(shutdown_guard_will_tick(&s) == SG_ACT_NONE, "waiting at %u s", i + 1);
	}
	CHECK(shutdown_guard_on_reboot_enter(&s, true), "reboot_enter arms failsafe");
	CHECK(!shutdown_guard_on_reboot_enter(&s, false), "reboot_enter is idempotent");
	for (unsigned i = 0; i < 20; i++) {
		CHECK(shutdown_guard_will_tick(&s) == SG_ACT_NONE, "willshutdown disarmed after reboot_enter");
	}
	for (unsigned i = 1; i < SHUTDOWN_GUARD_FAILSAFE_SEC; i++) {
		CHECK(shutdown_guard_failsafe_tick(&s) == SG_ACT_NONE, "failsafe waits at %u s", i);
	}
	CHECK(shutdown_guard_failsafe_tick(&s) == SG_ACT_LOADER_RETURN, "failsafe fires at %u s", SHUTDOWN_GUARD_FAILSAFE_SEC);
	CHECK(s.loader_why == SHUTDOWN_GUARD_WHY_HALT, "halt sets loader_why=3 (%llu)", (unsigned long long)s.loader_why);

	/* Enabled: restart (is_halt=false) sets loader_why=4 */
	shutdown_guard_init_state(&s, true);
	CHECK(shutdown_guard_on_reboot_enter(&s, false), "restart arms failsafe");
	CHECK(!shutdown_guard_on_willshutdown(&s), "willshutdown ignored once reboot_enter armed");
	for (unsigned i = 1; i < SHUTDOWN_GUARD_FAILSAFE_SEC; i++) {
		CHECK(shutdown_guard_failsafe_tick(&s) == SG_ACT_NONE, "restart failsafe waits at %u s", i);
	}
	CHECK(shutdown_guard_failsafe_tick(&s) == SG_ACT_LOADER_RETURN, "restart failsafe fires");
	CHECK(s.loader_why == SHUTDOWN_GUARD_WHY_REBOOT, "restart sets loader_why=4 (%llu)", (unsigned long long)s.loader_why);

	if (failures == 0) {
		printf("shutdown_guard_test: ok\n");
	}
	return failures ? 1 : 0;
}
