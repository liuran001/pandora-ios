/*
 * libhakios-weather.dylib, in Weather (etc/inject.conf): its pages take the finger (2026-12-22, iOS 27, 24A437).
 *
 * Weather's screen is one SwiftUI view, and the pages that scroll are UIKit scroll views below it. That view answers UIKit's "who is
 * under the finger" itself, and at some moment (after a while in one process, from the first touch in another) it answers "I am",
 * for every place: then the scroll views, which are there, enabled and right under the finger, never see it, and nothing scrolls.
 * Why it does so is not known. So, where its answer is itself and a scroll view that takes touches is seen there, the answer is that
 * scroll view's own. The SwiftUI view stays above it in the chain, so its own gestures (taps on a card) get the touch as before.
 * Where it is not wrong, nothing is changed. A first look only below the view that answers, through views that all take touches,
 * found none (2026-12-22, on the phone): now all of the window is looked through, for what is seen, whoever says it takes no touch;
 * and what stands between is told, for the cause. The first few are told on /dev/console ("hakios-weather: ...").
 */
#import <Foundation/Foundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DEPTH   60

static Class page_class, window_class;

static void
say(const char *format, ...)
{
	char line[400];
	int n = snprintf(line, sizeof(line), "hakios-weather: %s[%d]: ", getprogname(), getpid()), fd;
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static BOOL
flag(id view, const char *name)
{
	return ((BOOL (*)(id, SEL))objc_msgSend)(view, sel_getUid(name));
}

/* the view the frontmost scroll view at AT (in VIEW's coordinates) gives the finger to: nil when none lies there */
static id
page_at(id view, CGPoint at, id event, int depth)
{
	if (depth > DEPTH || flag(view, "isHidden") ||
	    ((CGFloat (*)(id, SEL))objc_msgSend)(view, sel_getUid("alpha")) < 0.01) {
		return nil;
	}
	if ([view isKindOfClass:page_class]) {
		return flag(view, "isScrollEnabled") && flag(view, "isUserInteractionEnabled") ? ((id (*)(id, SEL, CGPoint, id))objc_msgSend)(view, sel_getUid("hitTest:withEvent:"), at, event) : nil;
	}
	for (id below in [((id (*)(id, SEL))objc_msgSend)(view, sel_getUid("subviews")) reverseObjectEnumerator]) {
		CGPoint there = ((CGPoint (*)(id, SEL, CGPoint, id))objc_msgSend)(view, sel_getUid("convertPoint:toView:"), at, below);
		id hit = page_at(below, there, event, depth + 1);

		if (hit != nil) {
			return hit;
		}
	}
	return nil;
}

/* the views from VIEW up to the window, each that takes no touch, is not seen through or clips marked: "why was it not asked?" */
static void
tell_way(const char *what, id view)
{
	char line[330];
	int n = 0;

	for (int up = 0; view != nil && up < 30; up++, view = ((id (*)(id, SEL))objc_msgSend)(view, sel_getUid("superview"))) {
		CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(view, sel_getUid("frame"));

		n += snprintf(line + n, sizeof(line) - (size_t)n, " < %.34s %p%s %.0f,%.0f %.0fx%.0f", object_getClassName(view), (__bridge void *)view,
		    flag(view, "isUserInteractionEnabled") ? "" : " TAKES NO TOUCH", f.origin.x, f.origin.y, f.size.width, f.size.height);
		if (n > (int)sizeof(line) - 110) {
			say("%s%s", what, line);
			n = 0;
		}
	}
	if (n > 0) {
		say("%s%s", what, line);
	}
}

__attribute__((constructor))
static void
hakios_weather_init(void)
{
	Class view = objc_getClass("UIView");
	SEL test = sel_registerName("_hitTest:withEvent:windowServerHitTestWindow:");
	Method m = view ? class_getInstanceMethod(view, test) : NULL;

	page_class = objc_getClass("UIScrollView");
	window_class = objc_getClass("UIWindow");
	if (m == NULL || page_class == Nil || window_class == Nil || strcmp(method_getTypeEncoding(m), "@48@0:8{CGPoint=dd}16@32@40") != 0) {
		say("UIKit is not as expected: nothing done");
		return;
	}
	id (*before)(id, SEL, CGPoint, id, id) = (id (*)(id, SEL, CGPoint, id, id))method_getImplementation(m);
	method_setImplementation(m, imp_implementationWithBlock(^id(id self, CGPoint at, id event, id window) {
		id hit = before(self, test, at, event, window), page;
		static unsigned told;

		if (hit == nil || ![self isKindOfClass:window_class] || strstr(object_getClassName(hit), "NavigationStackHosting") == NULL) {
			return hit;
		}
		page = page_at(self, at, event, 0);
		if (told < 40) {
			if (told < 3) {
				tell_way("the one that answers:", hit);
				tell_way("the page:", page);
			}
			told++;
			say("SwiftUI keeps the finger at %.0f,%.0f for itself: %s%.60s", at.x, at.y, page ? "given to the page there, " : "no page there",
			    page ? object_getClassName(page) : "");
		}
		return page ?: hit;
	}));
	say("the pages are given the finger where SwiftUI forgets them");
}
