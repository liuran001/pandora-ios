/*
 * libhakios-findmy.dylib, injected into findmydeviced (etc/inject.conf): Find My's daemon stays up (iOS 27, 24A437).
 *
 * As it starts, -[FMDSupportedAccessoryRegistry defaultSupportedAccessoriesIfEnabled:YES] makes the list of the AirPods it knows by
 * itself, each with the sound "accessory_locateSound_lg.wav" of FindMyDevice.framework. The system image has no such file (only the
 * one for B515), -assetForProfile: answers nil, and nil in an array literal is an exception: the daemon ended about every ten seconds
 * (run r1226-all, 2026-12-26; main1 of 12-23 did not come that way). With NO the same method gives its list without those products.
 *
 * So: where the sound is not there, the method is asked with NO. AirPods are then not offered a sound to be found by.
 * One line on /dev/console: "hakios-findmy: ...".
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <unistd.h>

#define PROFILE_AIRPODS 2               /* the one profile -assetForProfile: has a sound for */

static void
say(const char *what)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);

	if (fd >= 0) {
		dprintf(fd, "hakios-findmy: %s\n", what);
		close(fd);
	}
}

static IMP theirs;

static id
my_defaults(id self, SEL sel, BOOL enabled)
{
	static bool said;

	if (enabled && ((id (*)(id, SEL, NSInteger))objc_msgSend)(self, sel_registerName("assetForProfile:"), PROFILE_AIRPODS) == nil) {
		enabled = NO;
		if (!said) {
			said = true;
			say("no accessory_locateSound_lg.wav in this system: the list of accessories without the AirPods it knows by itself");
		}
	}
	return ((id (*)(id, SEL, BOOL))theirs)(self, sel, enabled);
}

__attribute__((constructor)) static void
start(void)
{
	Class c = objc_getClass("FMDSupportedAccessoryRegistry");
	Method defaults = c ? class_getInstanceMethod(c, sel_registerName("defaultSupportedAccessoriesIfEnabled:")) : NULL;

	if (defaults == NULL || class_getInstanceMethod(c, sel_registerName("assetForProfile:")) == NULL) {
		say("its accessories' class is not as known: nothing changed");
		return;
	}
	theirs = method_setImplementation(defaults, (IMP)my_defaults);
}
