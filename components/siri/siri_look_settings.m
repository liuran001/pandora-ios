/*
 * libhakios-sirilook-settings: the Settings side of siri_look=1 (siri_look.m). The Siri row takes iOS 27's own "siri-intelligence"
 * icon in place of the classic one, and the Siri page is told that the later Siri is available, so it shows its new form.
 * Nothing is written, and no other program sees these answers. The page's own switches are Apple's: they are not handled here.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define ICON "com.apple.application-icon.siri-intelligence"
__attribute__((used, aligned(16))) static const char icon_name[] __asm__("_sirilook_icon_name") = ICON;
_Static_assert(sizeof(ICON) - 1 == 44, "the length is in the assembly below");

__attribute__((used)) static int look_on __asm__("_sirilook_on");

extern void icon_of_bundle(void) __asm__("_$s12SettingsHost0A18IconRepresentationV06bundleC00E10IdentifierACSS_tFZ");
extern void icon_of_type(void) __asm__("_$s12SettingsHost0A18IconRepresentationV6utType14typeIdentifierACSS_tFZ");

/* both: static (String) -> IconRepresentation; the string in x0/x1, the result's address in x8, the metatype in x20 */
__attribute__((naked)) static void
my_icon_of_bundle(void)
{
	__asm__ volatile(
	    "adrp x16, _sirilook_on@PAGE\n ldr w16, [x16, _sirilook_on@PAGEOFF]\n cbz w16, 1f\n"
	    "movz x16, #0x6f63\n movk x16, #0x2e6d, lsl #16\n movk x16, #0x7061, lsl #32\n movk x16, #0x6c70, lsl #48\n"
	    "cmp x0, x16\n b.ne 1f\n"
	    "movz x16, #0x2e65\n movk x16, #0x6973, lsl #16\n movk x16, #0x6972, lsl #32\n movk x16, #0xee00, lsl #48\n"
	    "cmp x1, x16\n b.ne 1f\n"
	    "movz x0, #44\n movk x0, #0xd000, lsl #48\n"
	    "adrp x1, _sirilook_icon_name@PAGE\n add x1, x1, _sirilook_icon_name@PAGEOFF\n sub x1, x1, #32\n"
	    "orr x1, x1, #0x8000000000000000\n"
	    "b _$s12SettingsHost0A18IconRepresentationV6utType14typeIdentifierACSS_tFZ\n"
	    "1: b _$s12SettingsHost0A18IconRepresentationV06bundleC00E10IdentifierACSS_tFZ\n");
}

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *mine, *theirs; } swaps[] = {
	{ (const void *)my_icon_of_bundle, (const void *)icon_of_bundle },
};

static void
say(NSString *text)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	const char *line = [NSString stringWithFormat:@"hakios-sirilook: Settings: %@\n", text].UTF8String;

	if (fd >= 0) {
		(void)write(fd, line, strlen(line));
		close(fd);
	}
}

/* boot-arg siri_look=1 */
static BOOL
asked_for(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 2;

	args[0] = ' ';
	return sysctlbyname("kern.bootargs", args + 1, &size, NULL, 0) == 0 && strstr(args, " siri_look=1") != NULL;
}

static void
answer(Class c, const char *name, uint64_t value, BOOL flag)
{
	Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName(name)) : NULL;
	IMP was = m != NULL ? method_getImplementation(m) : NULL;
	SEL sel = sel_registerName(name);
	__block BOOL told = NO;

	if (m == NULL) {
		say([NSString stringWithFormat:@"no -%s", name]);
		return;
	}
	if (flag) {
		method_setImplementation(m, imp_implementationWithBlock(^BOOL(id me) {
			if (!told) { told = YES; say([NSString stringWithFormat:@"%s held %d", name, ((BOOL (*)(id, SEL))was)(me, sel)]); }
			return (BOOL)value;
		}));
	} else {
		method_setImplementation(m, imp_implementationWithBlock(^uint64_t(id me) {
			if (!told) { told = YES; say([NSString stringWithFormat:@"%s held 0x%llx", name, ((uint64_t (*)(id, SEL))was)(me, sel)]); }
			return value;
		}));
	}
}

__attribute__((constructor)) static void
start(void)
{
	if (strcmp(getprogname(), "Preferences") != 0) {
		return;
	}
	/* what Settings starts (the HyperOS row's helper) would inherit this library and die in dyld: only Settings has SettingsHost */
	unsetenv("DYLD_INSERT_LIBRARIES");
	if (!asked_for()) {
		return;
	}
	look_on = 1;
	dlopen("/System/Library/PrivateFrameworks/AssistantServices.framework/AssistantServices", RTLD_LAZY);
	Class c = objc_getClass("AFSiriAvailability");

	answer(c, "isAvailable", 1, YES);
	answer(c, "desiredOrchestrationMode", 5, NO);
	answer(c, "desiredOrchestrationModeIfEnabled", 5, NO);
	answer(c, "unavailabilityReasons", 0, NO);
	answer(c, "isLinwoodCapableIgnoringUserSetting", 1, YES);
	answer(c, "isLinwoodCapableAndEverAvailable", 1, YES);
	answer(c, "linwoodEverAvailable", 1, YES);
	say(@"page and icon ready");
}
