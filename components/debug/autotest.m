/*
 * libhakios-autotest.dylib (2026-12-23, DIAGNOSTIC): a phone on the bench that nobody touches. Does NOTHING without boot-arg
 * autotest=STEPS, which only test packages have. In SpringBoard it takes the steps one by one, separated by commas:
 *   N         wait N seconds (the first ones count from SpringBoard's start)
 *   u, l, h   unlock (a phone without a passcode only: none is ever tried), lock, the home button
 *   c, C      Control Center opened, closed
 *   o:BUNDLE  open an application
 *   s, S      the screen as a picture, one pixel a point, or two
 *   d, D, v   to the application in front (this library is in Weather too): a page further down, to the top, its map tile told
 *   a:N, a    there as well (SpringBoard is shown no Metal device): the Astronomy wallpapers' view number N over everything
 *             (0 the Earth, 1 the Moon, ... 5), and away, with a word on each of its textures
 *   m         there as well: the layers that erase what is below them (destOut: the planets' content mask), what their surfaces hold
 *             in numbers, and hidden from then on: a planet that shows up then was erased by its mask
 *   n         the same layers shown again with a picture for a mask, clear in a disc in the middle: a hole of darkness round a disc is a
 *             filter that works (the fault is then in how the surface is read), everything gone is a filter that does not
 * A picture goes out over /dev/console, as a JPEG in base64 cut into lines "autotest: IMG number line/lines ...", twice, for lines
 * that got mixed with others', to be reassembled from the console log on the host. It shows what is on the owner's screen: keep captures local.
 */
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define APP_NOTE "com.ioshyper.autotest."

static void __attribute__((format(printf, 1, 2)))
say(const char *format, ...)
{
	char line[480];
	int n = snprintf(line, sizeof(line), "autotest: "), fd;
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static BOOL
steps_of(char *steps, size_t size)
{
	char args[2048];
	size_t len = sizeof(args) - 1;
	const char *p;

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return NO;
	}
	args[len] = 0;
	p = strncmp(args, "autotest=", 9) == 0 ? args : strstr(args, " autotest=");
	if (p == NULL) {
		return NO;
	}
	p = strchr(p, '=') + 1;
	snprintf(steps, size, "%.*s", (int)strcspn(p, " "), p);
	return steps[0] != 0;
}

/* OBJ's method NAME, when it has it: NO and a line when it has not */
static BOOL
has(id obj, const char *name)
{
	if (obj != nil && [obj respondsToSelector:sel_registerName(name)]) {
		return YES;
	}
	say("%s has no %s", obj ? object_getClassName(obj) : "(nothing)", name);
	return NO;
}

static id
one(const char *cls, const char *getter)
{
	id c = objc_getClass(cls);

	return has(c, getter) ? ((id (*)(id, SEL))objc_msgSend)(c, sel_registerName(getter)) : nil;
}

static void
picture(CGFloat scale)
{
	static int number;
	UIImage *(*screen)(void) = (UIImage *(*)(void))dlsym(RTLD_DEFAULT, "_UICreateScreenUIImage");
	UIImage *image = screen != NULL ? screen() : nil;
	int no = ++number;

	if (image == nil) {
		say("IMG %d: no picture (%s)", no, screen ? "none given" : "no _UICreateScreenUIImage");
		return;
	}
	CGSize to = UIScreen.mainScreen.bounds.size;
	UIGraphicsImageRendererFormat *f = [UIGraphicsImageRendererFormat preferredFormat];
	f.scale = scale;
	f.opaque = YES;
	f.preferredRange = UIGraphicsImageRendererFormatRangeStandard;
	NSData *jpeg = [[[UIGraphicsImageRenderer alloc] initWithSize:to format:f] JPEGDataWithCompressionQuality:0.6
	    actions:^(UIGraphicsImageRendererContext *c) {
		(void)c;
		[image drawInRect:CGRectMake(0, 0, to.width, to.height)];
	}];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		NSString *text = [jpeg base64EncodedStringWithOptions:0];
		int each = 180, lines = (int)((text.length + each - 1) / each);

		say("IMG %d: %lu bytes in %d lines, %.0fx%.0f", no, (unsigned long)jpeg.length, lines, to.width * scale, to.height * scale);
		for (int again = 0; again < 2; again++) {
			for (int i = 0; i < lines; i++) {
				NSUInteger at = (NSUInteger)i * each;
				say("IMG %d %d/%d %s;", no, i, lines,
				    [text substringWithRange:NSMakeRange(at, MIN((NSUInteger)each, text.length - at))].UTF8String);
				if (i % 4 == 3) {
					usleep(8000);
				}
			}
		}
		say("IMG %d: sent", no);
	});
}

static id
control_center(void)
{
	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if ([scene respondsToSelector:@selector(controlCenterController)]) {
			id c = ((id (*)(id, SEL))objc_msgSend)(scene, @selector(controlCenterController));

			if (c != nil) {
				return c;
			}
		}
	}
	say("no controlCenterController");
	return nil;
}

static void
awake(void)
{
	static id kept;
	id light = one("SBBacklightController", "sharedInstanceForMainDisplay"), idle;

	if (has(light, "turnOnScreenFullyWithBacklightSource:")) {
		((void (*)(id, SEL, long long))objc_msgSend)(light, sel_registerName("turnOnScreenFullyWithBacklightSource:"), 0);
	}
	if (kept == nil && (idle = one("SBIdleTimerGlobalCoordinator", "sharedInstance")) != nil &&
	    has(idle, "acquireIdleTimerDisableAssertionForReason:")) {
		kept = ((id (*)(id, SEL, id))objc_msgSend)(idle, sel_registerName("acquireIdleTimerDisableAssertionForReason:"), @"autotest");
	}
}

/*
 * The Astronomy wallpapers' own view (NanoUniverse), over everything: VISTA is 0 the Earth, 1 the Moon, ... as the wallpaper's
 * extension makes it (the renderer and the textures named calliope); NULL takes it away.
 */
static void
tell_atlases(void)
{
	id manager = one("CLKUIMetalResourceManager", "sharedMetalInstance");
	id all = manager ? [manager valueForKey:@"atlasesByUuid"] : nil;
	int n = 0;

	say("atlases: %s, %lu", manager ? object_getClassName(manager) : "no manager", (unsigned long)[all count]);
	for (id key in [all allKeys]) {
		id atlas = all[key], texture;

		if ([atlas isKindOfClass:NSClassFromString(@"NSValue")]) {
			atlas = [atlas nonretainedObjectValue];
		}
		if (++n > 40 || atlas == nil) {
			continue;
		}
		@try {
			texture = [atlas valueForKey:@"texture"];
			say("atlas %s: status %s, streaming %s (needs %s), dropped %s, %s x %s; texture %s format %lu %lux%lu mips %lu", [[key description] UTF8String],
			    [[[atlas valueForKey:@"status"] description] UTF8String], [[[atlas valueForKey:@"streaming"] description] UTF8String],
			    [[[atlas valueForKey:@"needsStreaming"] description] UTF8String],
			    [[[atlas valueForKey:@"numMipmapLevelsDropped"] description] UTF8String],
			    [[[atlas valueForKey:@"width"] description] UTF8String], [[[atlas valueForKey:@"height"] description] UTF8String],
			    texture ? object_getClassName(texture) : "none",
			    texture ? ((unsigned long (*)(id, SEL))objc_msgSend)(texture, sel_registerName("pixelFormat")) : 0,
			    texture ? ((unsigned long (*)(id, SEL))objc_msgSend)(texture, sel_registerName("width")) : 0,
			    texture ? ((unsigned long (*)(id, SEL))objc_msgSend)(texture, sel_registerName("height")) : 0,
			    texture ? ((unsigned long (*)(id, SEL))objc_msgSend)(texture, sel_registerName("mipmapLevelCount")) : 0);
		} @catch (id e) {
			say("atlas %s: %s", [[key description] UTF8String], [[e description] UTF8String]);
		}
	}
}

static void
astronomy(const char *vista)
{
	static UIWindow *window;
	Class configuration, view;
	id device, wanted, shown;
	UIWindowScene *on = nil;

	if (window != nil) {
		tell_atlases();
	}
	window.hidden = YES;
	window = nil;
	if (vista == NULL) {
		return;
	}
	void *nano = dlopen("/System/Library/PrivateFrameworks/NanoUniverse.framework/NanoUniverse", RTLD_NOW);
	if (nano == NULL) {
		say("astronomy: %s", dlerror());
		return;
	}
	/* (by the library, not by the name alone: WeatherUI, in SpringBoard too, has classes of the same names) */
	configuration = (__bridge Class)dlsym(nano, "OBJC_CLASS_$_NUNIAstronomyVistaConfiguration");
	view = (__bridge Class)dlsym(nano, "OBJC_CLASS_$_NUNIAstronomyVistaView");
	device = one("CLKDevice", "currentDevice");
	if (configuration == Nil || view == Nil || device == nil) {
		say("astronomy: no %s", configuration == Nil || view == Nil ? "NanoUniverse classes" : "CLKDevice");
		return;
	}
	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if ([scene isKindOfClass:UIWindowScene.class] && (on == nil || scene.activationState == UISceneActivationStateForegroundActive)) {
			on = (UIWindowScene *)scene;
		}
	}
	wanted = ((id (*)(id, SEL, id))objc_msgSend)(configuration, sel_registerName("defaultConfigurationWithDevice:"), device);
	((void (*)(id, SEL, unsigned long))objc_msgSend)(wanted, sel_registerName("setRendererStyle:"), 3);
	((void (*)(id, SEL, id))objc_msgSend)(wanted, sel_registerName("setTextureSuffix:"), @"calliope");
	window = on != nil ? [[UIWindow alloc] initWithWindowScene:on] : [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	window.windowLevel = 100000;
	window.backgroundColor = UIColor.darkGrayColor;        /* (what the view leaves out shows as this, not as black) */
	shown = ((id (*)(id, SEL, CGRect, id))objc_msgSend)([view alloc], sel_registerName("initWithFrame:configuration:"),
	    UIScreen.mainScreen.bounds, wanted);
	[window addSubview:shown];
	window.hidden = NO;
	((void (*)(id, SEL, unsigned long, unsigned long))objc_msgSend)(shown, sel_registerName("applyVista:transitionStyle:"),
	    strtoul(vista, NULL, 0), 0);
	((void (*)(id, SEL))objc_msgSend)(shown, sel_registerName("startAnimation"));
	say("astronomy: vista %s, scene %s", vista, on != nil ? "yes" : "no");
}

static void
step(const char *s)
{
	say("step %s", s);
	switch (s[0]) {
	case 's': picture(1); break;
	case 'S': picture(2); break;
	case 'u': {
		id lock = one("SBLockScreenManager", "sharedInstance");

		awake();
		if (has(lock, "unlockUIFromSource:withOptions:")) {
			BOOL ok = ((BOOL (*)(id, SEL, int, id))objc_msgSend)(lock, sel_registerName("unlockUIFromSource:withOptions:"), 2, @{});
			say("unlock: %s", ok ? "yes" : "no");
		}
		break;
	}
	case 'l': {
		id lock = one("SBLockScreenManager", "sharedInstance");

		if (has(lock, "lockUIFromSource:withOptions:")) {
			((void (*)(id, SEL, int, id))objc_msgSend)(lock, sel_registerName("lockUIFromSource:withOptions:"), 1, @{});
			awake();
		}
		break;
	}
	case 'h':
		if (has(UIApplication.sharedApplication, "_simulateHomeButtonPress")) {
			((void (*)(id, SEL))objc_msgSend)(UIApplication.sharedApplication, sel_registerName("_simulateHomeButtonPress"));
		}
		break;
	case 'c':
	case 'C': {
		id cc = control_center();
		const char *name = s[0] == 'c' ? "presentAnimated:" : "dismissAnimated:";

		if (cc != nil && has(cc, name)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(cc, sel_registerName(name), YES);
		}
		break;
	}
	case 'o': {
		id ws = one("LSApplicationWorkspace", "defaultWorkspace");

		if (s[1] == ':' && has(ws, "openApplicationWithBundleID:")) {
			BOOL ok = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("openApplicationWithBundleID:"), @(s + 2));
			say("open: %s", ok ? "yes" : "no");
		}
		break;
	}
	case 'a': case 'd': case 'D': case 'v': case 'm': case 'n': {
		char note[64];

		snprintf(note, sizeof(note), APP_NOTE "%c%s", s[0], s[0] == 'a' && s[1] == ':' ? s + 2 : "");
		notify_post(note);
		break;
	}
	default:
		say("not a step");
	}
}

static void
steps_run(char *steps)
{
	char *one_step;

	while ((one_step = strsep(&steps, ",")) != NULL) {
		if (one_step[0] >= '0' && one_step[0] <= '9') {
			sleep((unsigned)atoi(one_step));
			continue;
		}
		dispatch_sync(dispatch_get_main_queue(), ^{
			@try {
				step(one_step);
			} @catch (id e) {
				say("step %s threw %s", one_step, [[e description] UTF8String]);
			}
		});
	}
	say("done");
}

/* ---- in the application */

static void
each_view(UIView *view, void (^with)(UIView *))
{
	with(view);
	for (UIView *below in view.subviews) {
		each_view(below, with);
	}
}

static void
all_views(void (^with)(UIView *))
{
	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if ([scene isKindOfClass:UIWindowScene.class]) {
			for (UIWindow *w in ((UIWindowScene *)scene).windows) {
				each_view(w, with);
			}
		}
	}
}

static void
scroll(BOOL down)
{
	__block UIScrollView *best = nil;

	all_views(^(UIView *v) {
		UIScrollView *s = (UIScrollView *)v;
		CGRect at = [v convertRect:v.bounds toView:nil];

		if ([v isKindOfClass:UIScrollView.class] && s.contentSize.height > s.bounds.size.height + 50 && !v.hidden &&
		    at.origin.x > -10 && at.origin.x < 50 && (best == nil || s.contentSize.height > best.contentSize.height)) {
			best = s;
		}
	});
	if (best == nil) {
		say("%s: no page to scroll", getprogname());
		return;
	}
	CGFloat most = best.contentSize.height - best.bounds.size.height + best.adjustedContentInset.bottom, top = -best.adjustedContentInset.top;
	CGFloat to = down ? MIN(most, best.contentOffset.y + best.bounds.size.height * 0.6) : top;

	say("%s: %s: %.0f -> %.0f of %.0f", getprogname(), object_getClassName(best), best.contentOffset.y, to, most);
	[best setContentOffset:CGPointMake(best.contentOffset.x, to) animated:YES];
}

/* the map tile of Weather's page: where it is, its Swift variables' first bytes, what it holds */
static void
tell_tile(void)
{
	__block int n = 0;

	all_views(^(UIView *v) {
		if (strstr(object_getClassName(v), "WeatherMapSnapshotView") == NULL) {
			return;
		}
		CGRect r = [v convertRect:v.bounds toView:nil];
		say("tile %d: %s at %.0f,%.0f %.0fx%.0f", ++n, object_getClassName(v), r.origin.x, r.origin.y, r.size.width, r.size.height);
		for (const char *const *name = (const char *const[]){ "status", "debugLoadingStage", "snapshot", "needsBuild", "errorLabel",
		    "loadingIndicator", NULL }; *name != NULL; name++) {
			Ivar i = class_getInstanceVariable(object_getClass(v), *name);
			const uint8_t *b = i ? (const uint8_t *)(__bridge void *)v + ivar_getOffset(i) : NULL;

			if (b != NULL) {
				say("  %s: %02x%02x%02x%02x %02x%02x%02x%02x %02x", *name, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8]);
			}
		}
		each_view(v, ^(UIView *w) {
			say("  %s hidden %d alpha %.2f %.0fx%.0f contents %s", object_getClassName(w), w.hidden, w.alpha, w.bounds.size.width,
			    w.bounds.size.height, w.layer.contents ? object_getClassName(w.layer.contents) : "none");
		});
	});
	say("%s: %d map tiles", getprogname(), n);
}

/* what is in SURFACE (an IOSurface object, of 1 or 4 bytes a pixel): the first byte of 16 x 16 pixels, by value */
static void
tell_surface(id surface, const char *whose)
{
	unsigned long (*number)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	unsigned long w, h, row, each, n[3] = { 0, 0, 0 };
	unsigned format;
	const uint8_t *b;
	char rows[16 * 3 + 1] = "";

	if (![surface respondsToSelector:sel_registerName("bytesPerRow")] || ![surface respondsToSelector:sel_registerName("baseAddress")]) {
		say("%s: contents %s", whose, surface ? object_getClassName(surface) : "none");
		return;
	}
	w = number(surface, sel_registerName("width")), h = number(surface, sel_registerName("height"));
	row = number(surface, sel_registerName("bytesPerRow")), each = number(surface, sel_registerName("bytesPerElement"));
	format = ((unsigned (*)(id, SEL))objc_msgSend)(surface, sel_registerName("pixelFormat"));
	((int (*)(id, SEL, unsigned, unsigned *))objc_msgSend)(surface, sel_registerName("lockWithOptions:seed:"), 1, NULL);
	b = ((const uint8_t *(*)(id, SEL))objc_msgSend)(surface, sel_registerName("baseAddress"));
	for (unsigned long i = 0; b != NULL && w && h && i < 256; i++) {
		uint8_t v = b[(h * (i / 16) / 16) * row + (w * (i % 16) / 16) * each];

		n[v == 0 ? 0 : v == 255 ? 2 : 1]++;
		if (i / 16 == 8) snprintf(rows + (i % 16) * 3, 4, "%02x ", v);
	}
	((int (*)(id, SEL, unsigned, unsigned *))objc_msgSend)(surface, sel_registerName("unlockWithOptions:seed:"), 1, NULL);
	say("%s: surface %u '%c%c%c%c' %lux%lu, %lu bytes a row, %lu a pixel; of 256 pixels %lu are 0, %lu between, %lu 255; the middle row: %s", whose,
	    ((unsigned (*)(id, SEL))objc_msgSend)(surface, sel_registerName("surfaceID")), format >> 24, format >> 16 & 255, format >> 8 & 255,
	    format & 255, w, h, row, each, n[0], n[1], n[2], rows);
}

static id
disc(CGSize size)
{
	UIGraphicsImageRendererFormat *f = [UIGraphicsImageRendererFormat preferredFormat];

	f.scale = 1;
	f.opaque = NO;
	return (__bridge id)[[[UIGraphicsImageRenderer alloc] initWithSize:size format:f] imageWithActions:^(UIGraphicsImageRendererContext *c) {
		CGFloat d = MIN(size.width, size.height) * 0.7;

		[UIColor.blackColor setFill];
		[c fillRect:CGRectMake(0, 0, size.width, size.height)];
		CGContextSetBlendMode(c.CGContext, kCGBlendModeClear);
		CGContextFillEllipseInRect(c.CGContext, CGRectMake((size.width - d) / 2, (size.height - d) / 2, d, d));
	}].CGImage;
}

static int
unmask(CALayer *layer, int depth, BOOL picture_mask)
{
	int found = 0;
	NSString *filter = [layer.compositingFilter description];

	if (depth > 60) {
		return 0;
	}
	if ([filter containsString:@"estOut"]) {
		CALayer *above = layer.superlayer;

		say("mask: %s %.0fx%.0f in %s %.0fx%.0f, filter %s, opacity %.2f, was hidden %d", object_getClassName(layer), layer.bounds.size.width,
		    layer.bounds.size.height, object_getClassName(above), above.bounds.size.width, above.bounds.size.height, filter.UTF8String,
		    layer.opacity, layer.hidden);
		if (!picture_mask) tell_surface(layer.contents, "mask");
		[CATransaction begin];
		[CATransaction setDisableActions:YES];
		if (picture_mask && layer.bounds.size.width >= 1 && layer.bounds.size.height >= 1) {
			layer.contents = disc(layer.bounds.size);
		}
		layer.hidden = !picture_mask;
		[CATransaction commit];
		found++;
	}
	for (CALayer *below in [layer.sublayers copy]) {
		found += unmask(below, depth + 1, picture_mask);
	}
	return found;
}

static void
unmask_all(BOOL picture_mask)
{
	int found = 0;

	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if ([scene isKindOfClass:UIWindowScene.class]) {
			for (UIWindow *w in ((UIWindowScene *)scene).windows) {
				found += unmask(w.layer, 0, picture_mask);
			}
		}
	}
	say("%s: %d masks %s", getprogname(), found, picture_mask ? "shown again as a picture" : "told and hidden");
}

__attribute__((constructor))
static void
autotest_init(void)
{
	static char steps[900];

	if (!steps_of(steps, sizeof(steps))) {
		return;
	}
	if (strcmp(getprogname(), "SpringBoard") == 0) {
		say("SpringBoard[%d]: %s", getpid(), steps);
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			steps_run(steps);
		});
		return;
	}
	for (const char *k = "dDvmna012345"; *k; k++) {
		char note[64], key = *k;
		int token;

		snprintf(note, sizeof(note), APP_NOTE "%s%c", key >= '0' && key <= '9' ? "a" : "", key);
		notify_register_dispatch(note, &token, dispatch_get_main_queue(), ^(int t) {
			(void)t;
			if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive) {
				return;
			}
			if (key == 'v') {
				tell_tile();
			} else if (key == 'm' || key == 'n') {
				@try {
					unmask_all(key == 'n');
				} @catch (id e) {
					say("masks: threw %s", [[e description] UTF8String]);
				}
			} else if (key == 'a' || (key >= '0' && key <= '9')) {
				@try {
					astronomy(key == 'a' ? NULL : (const char[]){ key, 0 });
				} @catch (id e) {
					say("astronomy %c threw %s", key, [[e description] UTF8String]);
				}
			} else {
				scroll(key == 'd');
			}
		});
	}
}
