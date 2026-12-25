/*
 * The Home Screen's layout, built into the system (2026-11-24): libhakios-homescreen.dylib, put into SpringBoard by the
 * kernel (etc/inject.conf).
 *
 * The layout is SpringBoard's /var/mobile/Library/SpringBoard/IconState.plist, kept from boot to boot (var_flash=ufs keeps
 * /private/var). It was made on a boot without Camera on the Home Screen, so Camera stayed off it; iOS's own first layout
 * (SpringBoard.app/DefaultIconState~iphone.plist) has it between Photos and Mail. Here, once (the stamp FIX_STAMP holds
 * FIX), before SpringBoard reads its layout: when Camera (com.apple.camera) is nowhere in it -- dock, pages, folders --
 * it is put right after Photos (com.apple.mobileslideshow), or before Mail when Photos is not there, or at the end of the
 * first page. After that the layout is the user's: Camera moved or removed stays so.
 *
 * (2026-12-25) clock_still=N: the Clock icon. Its second hand sweeps on a display link, so that a Home Screen nobody touches is drawn
 * anew for as long as it is lit. iOS stops that itself in Low Power Mode (-sweepsSecondHand is the opposite of isLowPowerModeEnabled):
 * 1 answers NO there, and the hand moves once a second; 2 hides the hand (-effectivelyHidesSecondsHand), and the icon is drawn once a
 * minute. Not given, or 0: as iOS has it. (The idea to stop it: printlndarling/hakios-thyme 9534cf1.)
 * Lines on /dev/console: "hakios-homescreen: ...".
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define ICON_STATE @"/var/mobile/Library/SpringBoard/IconState.plist"
#define FIX_STAMP "/var/mobile/Library/SpringBoard/hakios-homescreen-fix"
#define FIX 1

static void
say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "hakios-homescreen: ");
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* whether ID is anywhere in LIST (strings, and folders' own iconLists) */
static BOOL
holds(NSArray *list, NSString *ident)
{
	for (id item in list) {
		if ([item isKindOfClass:[NSString class]] && [item isEqualToString:ident]) {
			return YES;
		}
		if ([item isKindOfClass:[NSDictionary class]]) {
			for (id inner in (NSArray *)item[@"iconLists"] ?: @[]) {
				if ([inner isKindOfClass:[NSArray class]] && holds(inner, ident)) {
					return YES;
				}
			}
		}
	}
	return NO;
}

static void
put_camera_back_once(void)
{
	char want[16], have[16] = "";
	snprintf(want, sizeof(want), "%d\n", FIX);
	int fd = open(FIX_STAMP, O_RDONLY);
	if (fd >= 0) {
		ssize_t n = read(fd, have, sizeof(have) - 1);
		have[n > 0 ? n : 0] = 0;
		close(fd);
	}
	if (strcmp(have, want) == 0) {
		return;
	}
	NSData *data = [NSData dataWithContentsOfFile:ICON_STATE];
	NSPropertyListFormat format = NSPropertyListBinaryFormat_v1_0;
	NSMutableDictionary *state = data != nil ? [NSPropertyListSerialization propertyListWithData:data
	    options:NSPropertyListMutableContainers format:&format error:NULL] : nil;
	if (![state isKindOfClass:[NSMutableDictionary class]]) {
		say("no layout yet (%s): iOS makes its own, with Camera", data != nil ? "unreadable" : "none");
	} else {
		NSMutableArray *pages = state[@"iconLists"];
		NSArray *dock = state[@"buttonBar"] ?: @[];
		BOOL there = holds(dock, @"com.apple.camera");
		for (NSArray *page in pages) {
			there = there || ([page isKindOfClass:[NSArray class]] && holds(page, @"com.apple.camera"));
		}
		if (there) {
			say("Camera is on the Home Screen already: nothing done");
		} else if (![pages isKindOfClass:[NSMutableArray class]] || pages.count == 0) {
			say("the layout has no pages: nothing done");
		} else {
			NSMutableArray *where = nil;
			NSUInteger at = NSNotFound;
			for (NSMutableArray *page in pages) {
				if (![page isKindOfClass:[NSMutableArray class]]) continue;
				NSUInteger photos = [page indexOfObject:@"com.apple.mobileslideshow"];
				NSUInteger mail = [page indexOfObject:@"com.apple.mobilemail"];
				if (photos != NSNotFound) { where = page; at = photos + 1; break; }
				if (mail != NSNotFound && where == nil) { where = page; at = mail; }
			}
			if (where == nil) {
				where = pages[0];
				at = where.count;
			}
			[where insertObject:@"com.apple.camera" atIndex:at];
			NSData *out = [NSPropertyListSerialization dataWithPropertyList:state format:format options:0 error:NULL];
			BOOL ok = out != nil && [out writeToFile:ICON_STATE atomically:YES];
			say("Camera put back on the Home Screen (page %lu, place %lu): %s", (unsigned long)[pages indexOfObjectIdenticalTo:where] + 1,
			    (unsigned long)at + 1, ok ? "written" : "NOT WRITTEN");
			if (!ok) {
				return;         /* (no stamp: tried again next start) */
			}
		}
	}
	fd = open(FIX_STAMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, want, strlen(want));
		close(fd);
	}
}

/* one BOOL method of the Clock icon's view answered with `answer' */
static BOOL
clock_answers(const char *selector, BOOL answer)
{
	Class view = objc_getClass("SBHClockApplicationIconImageView");
	Method method = view != Nil ? class_getInstanceMethod(view, sel_registerName(selector)) : NULL;

	if (method == NULL) {
		say("-[SBHClockApplicationIconImageView %s] is not there: the Clock icon is left as it is", selector);
		return NO;
	}
	method_setImplementation(method, imp_implementationWithBlock(^BOOL (__unused id icon) { return answer; }));
	return YES;
}

static void
clock_still(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;
	const char *at = args;
	int how = 0;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return;
	}
	while ((at = strstr(at, "clock_still=")) != NULL) {
		if (at == args || at[-1] == ' ') {
			how = atoi(at + strlen("clock_still="));
		}
		at++;
	}
	if (how == 1 && clock_answers("sweepsSecondHand", NO)) {
		say("the Clock icon's second hand moves once a second (clock_still=1)");
	} else if (how == 2 && clock_answers("effectivelyHidesSecondsHand", YES)) {
		say("the Clock icon has no second hand (clock_still=2)");
	}
}

__attribute__((constructor)) static void
hakios_homescreen_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	@autoreleasepool {
		put_camera_back_once();
		clock_still();
	}
}
