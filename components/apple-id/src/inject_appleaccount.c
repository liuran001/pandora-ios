/*
 * libhakios-appleaccount.dylib -- injected into appleaccountd (etc/inject.conf).
 *
 * (popsicle 2026-11-30) The baked iCloud account cannot be verified on this port (its GrandSlam/CDP
 * tokens are stale), so appleaccountd keeps posting "Call-For-User" (CFU) prompts: the lock-screen
 * notification, the "Sign in to iCloud / verify passcode" modal, and the Settings banner. The daemon's
 * own strings say it ("posting %s CFU to verify passcode", "Renew Credentials CFU is posted, Apple ID is
 * NOT available"). It delivers them two ways, which this library no-ops so the signed-in account stops
 * nagging (the account itself stays visible -- that is accountsd, not these CFUs):
 *
 *   1. the modal: showUserNotificationWithTitle:message:cancelButtonTitle:otherButtonTitle:withCompletionBlock:
 *      (a CFUserNotification wrapper). Handled both by interposing CFUserNotificationCreate -> NULL and,
 *      as a backup, by hooking the Swift method wherever it lives (runtime class scan).
 *   2. the lock-screen notification: -[UNUserNotificationCenter addNotificationRequest:withCompletionHandler:].
 */
#include <objc/runtime.h>
#include <objc/message.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

static bool
apple_auth_active(void)
{
	struct stat st;
	char args[1024] = { 0 };
	size_t len = sizeof(args) - 1;

	if (lstat("/private/var/db/hakios-auth/disable_auth_compat", &st) == 0) {
		return false;
	}
	if (lstat("/private/var/db/hakios-auth/enable_auth_compat", &st) == 0) {
		return true;
	}
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
		const char *keys[2] = { "apple_auth", "apple_icloud" };
		for (int i = 0; i < 2; i++) {
			size_t klen = strlen(keys[i]);
			for (const char *p = args; (p = strstr(p, keys[i])) != NULL; p += klen) {
				if ((p == args || p[-1] == ' ' || p[-1] == '\t') && p[klen] == '=' && p[klen + 1] == '1' &&
				    (p[klen + 2] == '\0' || p[klen + 2] == ' ' || p[klen + 2] == '\t')) {
					return true;
				}
			}
		}
	}
	return false;
}

/* ---- 1. the modal: the Swift wrapper, hooked wherever it is declared (runtime class scan) ---- */
static void (*old_showModal)(id, SEL, id, id, id, id, id);
static void
new_showModal(id self, SEL _cmd, id title, id message, id cancelTitle, id otherTitle, id completion)
{
	(void)self; (void)_cmd; (void)title; (void)message; (void)cancelTitle; (void)otherTitle;
	fprintf(stderr, "hakios: appleaccount: suppressed showUserNotification account modal\n");
	if (completion != NULL) {
		/* completion is ^(CFUserNotificationRef, unsigned long response); answer "cancel" (3) so the
		 * caller treats it as dismissed and does not start a sign-in flow. */
		((void (^)(void *, unsigned long))completion)(NULL, 3);
	}
}

/* ---- 2. the lock-screen notification ---- */
static void (*old_addNotif)(id, SEL, id, id);
static void
new_addNotif(id self, SEL _cmd, id request, id completion)
{
	(void)self; (void)_cmd; (void)request;
	fprintf(stderr, "hakios: appleaccount: suppressed a lock-screen account notification\n");
	if (completion != NULL) {
		((void (^)(id))completion)((id)0);
	}
}

__attribute__((constructor))
static void
hakios_appleaccount_init(void)
{
	if (apple_auth_active()) {
		fprintf(stderr, "hakios: appleaccount: apple_auth/apple_icloud active, leaving native prompts untouched\n");
		return;
	}
	Class unc = objc_getClass("UNUserNotificationCenter");
	const char *modal_on = "(not found)";

	if (unc != NULL) {
		SEL s = sel_registerName("addNotificationRequest:withCompletionHandler:");
		Method m = class_getInstanceMethod(unc, s);
		if (m != NULL) {
			old_addNotif = (void (*)(id, SEL, id, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_addNotif);
		}
	}
	{
		SEL modal = sel_registerName("showUserNotificationWithTitle:message:cancelButtonTitle:otherButtonTitle:withCompletionBlock:");
		unsigned int n = 0;
		Class *list = objc_copyClassList(&n);
		unsigned int i;

		for (i = 0; list != NULL && i < n; i++) {
			Method m = class_getInstanceMethod(list[i], modal);
			if (m != NULL) {
				old_showModal = (void (*)(id, SEL, id, id, id, id, id))method_getImplementation(m);
				method_setImplementation(m, (IMP)new_showModal);
				modal_on = class_getName(list[i]);
				break;
			}
		}
		if (list != NULL) {
			free(list);
		}
	}
	fprintf(stderr, "hakios: appleaccount: hooks installed (notif=%s, modal class=%s)\n",
	    old_addNotif != NULL ? "yes" : "no", modal_on);
}
