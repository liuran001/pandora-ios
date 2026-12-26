/*
 * libhakios-sirilook: iOS 27's own Apple Intelligence look (the light around the edge, the wave) with today's Siri behind it.
 * Off unless the boot line has siri_look=1. SpringBoard, Siri, SystemVoiceAssistant and Settings are then told that the "system
 * assistant experience" is there and on. It is the look only: no model comes with it and the answers stay the classic Siri's.
 * The later Siri ("Linwood"), which needs Apple's models, stays off, and the daemons that talk to Apple read the real values.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static void
say(NSString *s)
{
	NSString *line = [NSString stringWithFormat:@"hakios-sirilook: %s: %@\n", getprogname(), s];
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		const char *c = line.UTF8String;
		write(fd, c, strlen(c));
		close(fd);
	}
}

static void
say_once(NSString *key, NSString *what)
{
	static NSMutableSet *said;
	static dispatch_once_t once;
	BOOL fresh = NO;

	dispatch_once(&once, ^{ said = [NSMutableSet new]; });
	@synchronized (said) {
		if (![said containsObject:key] && said.count < 80) {
			[said addObject:key];
			fresh = YES;
		}
	}
	if (fresh) {
		say([NSString stringWithFormat:@"%@ %@", key, what]);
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

static NSString *
boot_uuid(void)
{
	char text[64] = "";
	size_t size = sizeof(text) - 1;

	return sysctlbyname("kern.bootsessionuuid", text, &size, NULL, 0) == 0 && text[0] ? @(text) : nil;
}

static id (*real_object)(id, SEL, NSString *);
static id (*real_string)(id, SEL, NSString *);

static id
my_object(id self, SEL sel, NSString *key)
{
	id value = real_object(self, sel, key);

	if (![key isKindOfClass:NSString.class] || ![key hasPrefix:@"com.apple.gms."]) {
		return value;
	}
	id mine = value;
	if ([key isEqualToString:@"com.apple.gms.availability.reasons"]) {
		mine = @[];
	} else if ([key isEqualToString:@"com.apple.gms.availability.updatedSinceBootUUID"]) {
		mine = boot_uuid() ?: value;    /* (an answer of an earlier boot is not taken) */
	} else if ([key isEqualToString:@"com.apple.gms.availability.accessNotGrantedUseCases"] && value == nil) {
		mine = @[];
	}
	NSString *text = value == nil ? @"nothing" : [value description];
	say_once(key, [NSString stringWithFormat:@"holds %@ (%@)%@", text.length > 120 ? [text substringToIndex:120] : text,
	    value == nil ? @"-" : NSStringFromClass([value class]), mine != value ? @", answered: available" : @""]);
	return mine;
}

static id
my_string(id self, SEL sel, NSString *key)
{
	id value = real_string(self, sel, key);

	if ([key isKindOfClass:NSString.class] && [key isEqualToString:@"com.apple.gms.availability.updatedSinceBootUUID"]) {
		say_once(@"(string) updatedSinceBootUUID", @"answered: this boot");
		return boot_uuid() ?: value;
	}
	return value;
}

/* SpringBoard only: a third start within three minutes goes without this library, so a crash here cannot loop */
static BOOL
starts_too_often(void)
{
	const char *path = "/private/var/tmp/sirilook-sb";
	time_t at[2] = { 0, 0 }, now = time(NULL);
	int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
	BOOL often = NO;

	if (fd < 0) {
		return NO;
	}
	if (pread(fd, at, sizeof(at), 0) == (ssize_t)sizeof(at)) {
		often = at[0] <= now && now - at[0] < 180;
	}
	at[0] = at[1];
	at[1] = now;
	(void)pwrite(fd, at, sizeof(at), 0);
	close(fd);
	return often;
}

static BOOL yes(id self, SEL sel) { say_once(NSStringFromSelector(sel), @"answered YES"); return YES; }

static void
answer_yes(Class cls, const char *name)
{
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;
	const char *type = m != NULL ? method_getTypeEncoding(m) : NULL;

	if (type != NULL && (type[0] == 'B' || type[0] == 'c')) {
		method_setImplementation(m, (IMP)yes);
	} else {
		say([NSString stringWithFormat:@"no %s", name]);
	}
}

__attribute__((constructor)) static void
start(void)
{
	static const char *const programs[] = { "SpringBoard", "Siri", "SystemVoiceAssistant", "Preferences" };
	const char *me = getprogname();
	BOOL ours = NO;
	Method m;

	for (int i = 0; i < 4; i++) {
		ours |= strcmp(me, programs[i]) == 0;
	}
	if (!ours || !asked_for()) {
		return;                 /* (a child that inherited the variable) */
	}
	if (strcmp(me, "SpringBoard") == 0 && starts_too_often()) {
		say(@"third start within three minutes: left out");
		return;
	}
	if ((m = class_getInstanceMethod(NSUserDefaults.class, @selector(objectForKey:))) != NULL) {
		real_object = (void *)method_getImplementation(m);
		method_setImplementation(m, (IMP)my_object);
	}
	if ((m = class_getInstanceMethod(NSUserDefaults.class, @selector(stringForKey:))) != NULL) {
		real_string = (void *)method_getImplementation(m);
		method_setImplementation(m, (IMP)my_string);
	}
	dlopen("/System/Library/PrivateFrameworks/AssistantServices.framework/AssistantServices", RTLD_LAZY);
	Class status = objc_getClass("AFSystemAssistantExperienceStatusManager");

	answer_yes(status, "deviceSupportsSAE");
	answer_yes(status, "saeAvailable");
	answer_yes(status, "saeEnabled");
	if (status != Nil) {
		answer_yes(object_getClass(status), "deviceSupportsSAE");
		answer_yes(object_getClass(status), "saeAvailable");
		answer_yes(object_getClass(status), "isSAEEnabled");
	}
	say(@"loaded");
}
