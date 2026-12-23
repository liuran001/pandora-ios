/*
 * libhakios-sims.dylib: both SIMs told to the apps and daemons that ask CoreTelephony for them and have no library of ours that
 * does it (sims.h): the Phone app, the in-call screen, Contacts, callservicesd. (etc/inject.conf)
 *
 * Lines on /dev/console: "hakios-sims: ...".
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int said;
	char line[400];
	int n = snprintf(line, sizeof(line), "hakios-sims: %s[%d]: ", getprogname(), getpid()), fd;
	va_list ap;

	if (said++ > 40) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

#include "sims.h"

__attribute__((constructor))
static void
hakios_sims_init(void)
{
	@autoreleasepool {
		if (sims_answer()) {
			say("both SIMs are told here, when two are in use");
		}
	}
}
