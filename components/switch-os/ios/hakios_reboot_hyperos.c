/*
 * hakios_reboot_hyperos.c — Setuid-root helper for switching from iOS 27 straight back to HyperOS.
 *
 * 1. Arms the kernel's one-time 4 KB wish block ("IOSHNEXTand" at 95 MiB in the menu boot partition)
 *    via sysctl kern.hakios.switch_hyperos=1 (whitelisted single-block UFS write in drivers/board/ufs.c).
 * 2. Calls sync() and reboot(0) (falling back to reboot3(0)) so the boot menu erases the wish,
 *    marks the iOS boot slot unbootable, and boots directly into HyperOS with zero manual keys.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern int reboot(int howto);
extern int reboot3(uint64_t howto);

int
main(void)
{
	int one = 1;

	(void)setuid(0);
	(void)setgid(0);
	if (sysctlbyname("kern.hakios.switch_hyperos", NULL, NULL, &one, sizeof(one)) != 0) {
		fprintf(stderr, "hakios-reboot-hyperos: kern.hakios.switch_hyperos failed (errno=%d); rebooting to menu\n",
		    errno);
	}
	sync();
	if (reboot(0) != 0) {
		(void)reboot3(0);
	}
	return errno ? 1 : 0;
}
