/*
 * libhakios-dialer.dylib, in the Phone app (etc/inject.conf): the keypad's delete and "Add Number" buttons are there with the
 * first digit (2026-12-22, iOS 27, 24A437).
 *
 * The keypad's number (CallsDialer: PHHandsetDialerLCDView) shows and hides both with
 * -updateAddAndDeleteButtonForText:name:animated:, which goes by the number alone. A key press only sets the text: that call comes
 * with the answer of the search among the contacts and recent calls, late here, or never: the owner could not delete a digit for a
 * long time. So it is made with the text already. How long the search took is told on /dev/console ("hakios-dialer: ...").
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *text)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "hakios-dialer: %s[%d]: %s\n", getprogname(), getpid(), text), fd;

	if (n > 0 && (fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		write(fd, line, strnlen(line, sizeof(line)));
		close(fd);
	}
}

static CFAbsoluteTime changed;          /* when the number changed and the search has not answered yet; 0: it has */

static void
hook_keypad(void)
{
	static BOOL done;
	Class lcd = objc_getClass("PHHandsetDialerLCDView");
	SEL set = sel_registerName("setText:needsFormat:"), buttons = sel_registerName("updateAddAndDeleteButtonForText:name:animated:");
	SEL found = sel_registerName("setContactSearchResults:hasCompleteMatch:");
	Method m;

	if (done || lcd == Nil) {
		return;
	}
	done = YES;
	if ((m = class_getInstanceMethod(lcd, set)) == NULL || strncmp(method_getTypeEncoding(m), "v28@0:8@16B24", 13) != 0 ||
	    ![lcd instancesRespondToSelector:buttons]) {
		say("the keypad's number is not as expected: nothing done");
		return;
	}
	void (*was)(id, SEL, id, BOOL) = (void (*)(id, SEL, id, BOOL))method_getImplementation(m);
	method_setImplementation(m, imp_implementationWithBlock(^(id self, NSString *text, BOOL format) {
		was(self, set, text, format);
		changed = [text length] > 0 ? CFAbsoluteTimeGetCurrent() : 0;
		((void (*)(id, SEL, id, id, BOOL))objc_msgSend)(self, buttons, text, nil, NO);
	}));
	if ((m = class_getInstanceMethod(lcd, found)) != NULL && strncmp(method_getTypeEncoding(m), "v28@0:8@16B24", 13) == 0) {
		void (*answered)(id, SEL, id, BOOL) = (void (*)(id, SEL, id, BOOL))method_getImplementation(m);

		method_setImplementation(m, imp_implementationWithBlock(^(id self, id results, BOOL complete) {
			static unsigned told;
			char line[100];

			if (changed != 0 && told < 30) {
				told++;
				snprintf(line, sizeof(line), "the search answered after %.0f ms", (CFAbsoluteTimeGetCurrent() - changed) * 1000);
				say(line);
			}
			changed = 0;
			answered(self, found, results, complete);
		}));
	}
	say("the keypad's delete and add buttons come with the first digit");
}

__attribute__((constructor))
static void
hakios_dialer_init(void)
{
	hook_keypad();
	dispatch_async(dispatch_get_main_queue(), ^{ hook_keypad(); });
}
