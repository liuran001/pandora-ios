/*
 * libhakios-mapswidget.dylib, in GeneralMapsWidget: render Maps widget snapshots in-process (boot-arg maps_widget=1).
 *
 * MapKit's external snapshot service (MapKit.SnapshotService) returns an opaque black IOSurface or is jetsam-killed
 * before completing; rendering in-process keeps camera, annotations, scale, and traits, and setting
 * _rendersInBackground prevents WidgetKit backgrounding from stalling the draw until the widget cancels it.
 *
 * Does nothing unless boot-arg maps_widget=1 is set and process is GeneralMapsWidget. Verified against iOS 27
 * (24A437) MapKit: -[MKMapSnapshotOptions _useSnapshotService] and -[_rendersInBackground] both have encoding
 * "B16@0:8".
 *
 * Ported from tiann/iDroid (guest/maps/MapSnapshot.m, commit 89b47d9).
 * Lines on /dev/console: "hakios-maps-widget: ...".
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void __attribute__((format(printf, 1, 2)))
say(const char *format, ...)
{
	char line[256];
	int n = snprintf(line, sizeof(line), "hakios-maps-widget: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static bool
boot_arg_is_one(const char *name)
{
	char args[2048];
	size_t len = sizeof(args) - 1;
	size_t nlen = strlen(name);

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return false;
	}
	args[len] = '\0';
	for (const char *p = args; (p = strstr(p, name)) != NULL; p += nlen) {
		if ((p == args || p[-1] == ' ') && p[nlen] == '=' && p[nlen + 1] == '1' &&
		    (p[nlen + 2] == '\0' || p[nlen + 2] == ' ')) {
			return true;
		}
	}
	return false;
}

static BOOL
use_snapshot_service(id options, SEL cmd)
{
	(void)options;
	(void)cmd;
	return NO;
}

static BOOL
renders_in_background(id options, SEL cmd)
{
	(void)options;
	(void)cmd;
	return YES;
}

__attribute__((constructor))
static void
hakios_maps_widget_init(void)
{
	const char *name = getprogname();
	Class options;
	Method service, background;
	const char *service_types, *bg_types;

	if (name == NULL || strcmp(name, "GeneralMapsWidget") != 0) {
		return;
	}
	if (!boot_arg_is_one("maps_widget")) {
		return;
	}
	(void)dlopen("/System/Library/Frameworks/MapKit.framework/MapKit", RTLD_LAZY | RTLD_LOCAL);
	options = objc_lookUpClass("MKMapSnapshotOptions");
	service = options != Nil ? class_getInstanceMethod(options, sel_registerName("_useSnapshotService")) : NULL;
	background = options != Nil ? class_getInstanceMethod(options, sel_registerName("_rendersInBackground")) : NULL;
	service_types = service != NULL ? method_getTypeEncoding(service) : NULL;
	bg_types = background != NULL ? method_getTypeEncoding(background) : NULL;
	if (service_types == NULL || bg_types == NULL ||
	    strcmp(service_types, "B16@0:8") != 0 || strcmp(bg_types, "B16@0:8") != 0) {
		say("MKMapSnapshotOptions selectors missing or unexpected encoding (%s / %s): left alone",
		    service_types ? service_types : "nil", bg_types ? bg_types : "nil");
		return;
	}
	method_setImplementation(background, (IMP)renders_in_background);
	method_setImplementation(service, (IMP)use_snapshot_service);
	say("maps_widget=1: MKMapSnapshotOptions rendering in-process (background=YES, snapshotService=NO)");
}
