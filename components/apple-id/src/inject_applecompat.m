/*
 * inject_applecompat.m: /hakios/lib/libhakios-applecompat.dylib, in akd, accountsd, cdpd and cloudd (etc/inject.conf).
 *
 * Three places where Apple's account daemons cannot go on, on a phone with no Secure Enclave, no passcode and a network
 * without QUIC. Each has a boot-arg and is OFF without it; with none given for its process this library does nothing.
 *
 *   apple_kc=1   akd and accountsd. A credential that may only be kept behind a passcode ("akpu") or a SecAccessControl is
 *                refused by securityd here, and akd ends the whole sign-in over the one such token it stores,
 *                com.apple.gs.icloud.storage.buy (seen on 16.5: inject_kc.c). akd's item descriptors name the class
 *                "after first unlock, this device only" in its place; in accountsd a refused item is offered once more
 *                under that class, and looked for and removed there too. Never for a key that lives in a Secure Enclave
 *                (kSecAttrTokenID): there is no stand-in for one here. The credential itself is Apple's, unchanged.
 *                NOTE: such an item is then guarded no better than the rest of this phone's keychain.
 *                From: inject_kc.c (the finding); akshaynexus/OneiOS 3a000d4c tools/sapd/compat/OneiOSAppleID.mm 111-230 (hooking ACDKeychain, not
 *                the C functions, which calls inside the shared cache do not go through); UniXNU/UniXNU 484b8a6c
 *                scripts/apple-auth-compat/ios_auth_compat.m 180-242 (the mapping).
 *
 *   apple_cdp=1  cdpd. After a sign-in it wants to repair "Cloud Data Protection" (iCloud Keychain): it asks for the
 *                passcode of another device of the owner, without end here, and with a right answer it would try to put
 *                this phone into the owner's circle of trust. It is told the truth in its own words: sign-in goes on,
 *                Cloud Data Protection is not enabled, no repair is due, and one asked for is cancelled.
 *                iCloud Keychain and end-to-end encrypted data stay unavailable.
 *                From: UniXNU 484b8a6c ios_auth_compat.m 1618-1805. Different here: a repair is reported as cancelled,
 *                not as done, and the names are those of 27.0 (24A437).
 *
 *   apple_h3=1   cloudd. Its requests are marked "HTTP/3 capable" and try QUIC first, which this phone's path does not
 *                carry (see disable_http3() in inject_store.c). The mark is taken off; TLS over TCP as ever.
 *                From: UniXNU 484b8a6c ios_auth_compat.m 1807-1921 (C2RequestOptions; its other half, an invented
 *                persona, is not needed here).
 *
 * A method is only replaced when it is the class's own and has exactly the types 24A437 gives it. Nothing here logs a
 * name, a value or a service: numbers only.
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

static bool
auth_master_disabled(void)
{
	struct stat st;
	return lstat("/private/var/db/hakios-auth/disable_auth_compat", &st) == 0;
}

static bool
auth_master_enabled(void)
{
	struct stat st;
	if (auth_master_disabled()) {
		return false;
	}
	return lstat("/private/var/db/hakios-auth/enable_auth_compat", &st) == 0;
}

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int fd, n = snprintf(line, sizeof(line), "hakios: applecompat(%s): ", getprogname());

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static bool
boot_arg_one(const char *key)
{
	char args[1024] = { 0 };
	size_t len = sizeof(args) - 1, klen = strlen(key);

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return false;
	}
	for (const char *p = args; (p = strstr(p, key)) != NULL; p += klen) {
		if ((p == args || p[-1] == ' ' || p[-1] == '\t') && p[klen] == '=' && p[klen + 1] == '1' &&
		    (p[klen + 2] == '\0' || p[klen + 2] == ' ' || p[klen + 2] == '\t')) {
			return true;
		}
	}
	return false;
}

struct hook {
	const char *class_name;
	const char *selector;
	bool class_method;
	const char *types;
	IMP replacement;
	IMP *original;
	bool done;
};

/* ---- akd: the keychain class ---- */

static id (*old_class_aaf)(id, SEL, unsigned long long);
static id (*old_class_ak)(id, SEL, unsigned long long);

/* the descriptor's number for a class as the keychain's name for it; one name is another here, for writing and reading */
static id
class_without_passcode(id name)
{
	static atomic_flag told = ATOMIC_FLAG_INIT;

	if (![name isKindOfClass:[NSString class]] ||
	    ![name isEqualToString:(__bridge id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly]) {
		return name;
	}
	if (!atomic_flag_test_and_set(&told)) {
		say("a passcode-only item goes under after-first-unlock");
	}
	return (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
}

static id
new_class_aaf(id self, SEL cmd, unsigned long long which)
{
	return class_without_passcode(old_class_aaf(self, cmd, which));
}

static id
new_class_ak(id self, SEL cmd, unsigned long long which)
{
	return class_without_passcode(old_class_ak(self, cmd, which));
}

/* ---- accountsd: the keychain class ---- */

typedef void (*acd_item_fn)(id, SEL, id, id, id, id, id, NSError * __autoreleasing *);
static acd_item_fn old_add, old_update;
static id (*old_password)(id, SEL, id, id, id, BOOL, id, NSError * __autoreleasing *);
static BOOL (*old_remove)(id, SEL, id, id, id, id, NSError * __autoreleasing *);

/* options without what needs a passcode, or nil when that is not what they ask for */
static NSDictionary *
without_passcode(id options)
{
	NSMutableDictionary *plain;
	id access;
	bool guarded;

	if (![options isKindOfClass:[NSDictionary class]] || options[(__bridge id)kSecAttrTokenID] != nil) {
		return nil;
	}
	access = options[(__bridge id)kSecAttrAccessible];
	guarded = options[(__bridge id)kSecAttrAccessControl] != nil;
	if (!guarded && !([access isKindOfClass:[NSString class]] &&
	    [access isEqualToString:(__bridge id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly])) {
		return nil;
	}
	plain = [options mutableCopy];
	[plain removeObjectForKey:(__bridge id)kSecAttrAccessControl];
	/* (an item that iCloud Keychain carries may not be "this device only") */
	plain[(__bridge id)kSecAttrAccessible] = [plain[(__bridge id)kSecAttrSynchronizable] isEqual:@YES] ?
	    (__bridge id)kSecAttrAccessibleAfterFirstUnlock : (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
	return plain;
}

static void
item_stored(acd_item_fn old, const char *what, id self, SEL cmd, id service, id user, id group, id value, id options,
    NSError * __autoreleasing *error)
{
	NSError *first = nil, *second = nil;
	NSDictionary *plain;

	old(self, cmd, service, user, group, value, options, &first);
	/* (an item that is there already, a missing entitlement: no other class changes those) */
	if (first != nil && first.code != errSecDuplicateItem && first.code != errSecMissingEntitlement && (plain = without_passcode(options)) != nil) {
		old(self, cmd, service, user, group, value, plain, &second);
		say("%s with a passcode-only class: %ld, without it: %ld", what, (long)first.code,
		    second != nil ? (long)second.code : 0L);
		first = second;
	}
	if (error != NULL && first != nil) {
		*error = first;
	}
}

static void
new_add(id self, SEL cmd, id service, id user, id group, id data, id options, NSError * __autoreleasing *error)
{
	item_stored(old_add, "add", self, cmd, service, user, group, data, options, error);
}

static void
new_update(id self, SEL cmd, id service, id user, id group, id values, id options, NSError * __autoreleasing *error)
{
	item_stored(old_update, "update", self, cmd, service, user, group, values, options, error);
}

/* what was put away above is looked for there as well ... */
static id
new_password(id self, SEL cmd, id service, id user, id group, BOOL keybag, id options, NSError * __autoreleasing *error)
{
	NSError *first = nil;
	id found = old_password(self, cmd, service, user, group, keybag, options, &first);
	NSDictionary *plain;

	if (found == nil && (plain = without_passcode(options)) != nil) {
		found = old_password(self, cmd, service, user, group, keybag, plain, NULL);
	}
	if (error != NULL && found == nil && first != nil) {
		*error = first;
	}
	return found;
}

/* ... and does not outlive a sign-out */
static BOOL
new_remove(id self, SEL cmd, id service, id user, id group, id options, NSError * __autoreleasing *error)
{
	NSDictionary *plain = without_passcode(options);
	BOOL other = plain != nil && old_remove(self, cmd, service, user, group, plain, NULL);

	return old_remove(self, cmd, service, user, group, options, error) || other;
}

/* ---- cdpd: no repair of what cannot be had ---- */

typedef void (^done2)(BOOL, NSError *);
typedef void (^done3)(BOOL, BOOL, NSError *);

static void (*old_handle)(id, SEL, id, id, id);
static void (*old_repair_cdp)(id, SEL, id, id, id);
static void (*old_repair_pdp)(id, SEL, id, id, id);
static void (*old_should)(id, SEL, id, BOOL, id);
static void (*old_should_auth)(id, SEL, id, BOOL, id);
static void (*old_should_escrow)(id, SEL, id, BOOL, id);
static void (*old_followup)(id, SEL, id, id);

/* is this block one of the types it is about to be called with (quoted class names and stack offsets stripped)? */
static bool
block_is(id block, const char *types)
{
	static const char *(*signature)(const void *);
	static dispatch_once_t once;
	static atomic_flag told_nosig = ATOMIC_FLAG_INIT;
	const char *have;
	char plain[64];
	size_t n = 0;
	bool quoted = false;

	if (block == nil) {
		return false;
	}
	dispatch_once(&once, ^{
		signature = (const char *(*)(const void *))dlsym(RTLD_DEFAULT, "_Block_signature");
	});
	have = signature != NULL ? signature((__bridge const void *)block) : NULL;
	if (have == NULL) {
		/* NSXPCConnection reply blocks sometimes omit BLOCK_HAS_SIGNATURE; put_in() already verified
		 * the exact CDPDClientHandler selector and ObjC method encoding on 24A437. */
		if (!atomic_flag_test_and_set(&told_nosig)) {
			say("a completion had no block signature: proceeding on verified selector");
		}
		return true;
	}
	for (; *have != '\0' && n < sizeof(plain) - 1; have++) {
		if (*have == '"') {
			quoted = !quoted;
		} else if (!quoted && !(*have >= '0' && *have <= '9')) {
			/* normalize BOOL ('B') and signed char ('c') */
			plain[n++] = (*have == 'c') ? 'B' : *have;
		}
	}
	plain[n] = '\0';
	if (strcmp(plain, types) == 0) {
		return true;
	}
	say("a completion of an unknown kind (%s != %s): left to Apple's code", plain, types);
	return false;
}

#define TWO     "v@?B@"
#define THREE   "v@?BB@"

static void
answer2(id block, const char *what, BOOL yes, NSError *error)
{
	done2 done = [block copy];

	say("%s: answered %s%s", what, yes ? "yes" : "no", error != nil ? " (cancelled)" : "");
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		done(yes, error);
	});
}

static NSError *
cancelled(void)
{
	return [NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil];
}

static void
new_handle(id self, SEL cmd, id context, id ui, id completion)
{
	/* (without a page to ask on it never waits for anybody: Apple's own answer then) */
	if (ui == nil || !block_is(completion, THREE)) {
		old_handle(self, cmd, context, ui, completion);
		return;
	}
	done3 done = [completion copy];

	say("Cloud Data Protection: sign-in goes on, not enabled");
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		done(YES, NO, nil);     /* sign-in may complete; Cloud Data Protection is not on */
	});
}

static void
new_repair_cdp(id self, SEL cmd, id context, id ui, id completion)
{
	if (ui == nil || !block_is(completion, TWO)) {
		old_repair_cdp(self, cmd, context, ui, completion);
		return;
	}
	answer2(completion, "repair", NO, cancelled());
}

static void
new_repair_pdp(id self, SEL cmd, id context, id ui, id completion)
{
	if (ui == nil || !block_is(completion, TWO)) {
		old_repair_pdp(self, cmd, context, ui, completion);
		return;
	}
	answer2(completion, "repair (PDP)", NO, cancelled());
}

static void
new_should(id self, SEL cmd, id context, BOOL fetch, id completion)
{
	if (!block_is(completion, TWO)) {
		old_should(self, cmd, context, fetch, completion);
		return;
	}
	answer2(completion, "repair due", NO, nil);
}

static void
new_should_auth(id self, SEL cmd, id context, BOOL fetch, id completion)
{
	if (!block_is(completion, TWO)) {
		old_should_auth(self, cmd, context, fetch, completion);
		return;
	}
	answer2(completion, "authenticated repair due", NO, nil);
}

static void
new_should_escrow(id self, SEL cmd, id context, BOOL cache, id completion)
{
	if (!block_is(completion, TWO)) {
		old_should_escrow(self, cmd, context, cache, completion);
		return;
	}
	answer2(completion, "escrow repair due", NO, nil);
}

static BOOL (*old_allow_enroll)(id, SEL);

static BOOL
new_allow_enroll(id self, SEL cmd)
{
	(void)self, (void)cmd;
	return NO;
}

static void
new_followup(id self, SEL cmd, id context, id completion)
{
	if (!block_is(completion, TWO)) {
		old_followup(self, cmd, context, completion);
		return;
	}
	answer2(completion, "follow-up in Settings", YES, nil);
}

/* ---- cloudd: no QUIC ---- */

/* (a "copy" method: the caller owns what comes back, and ARC has to be told so for a plain C function) */
static id (*old_decorate)(id, SEL, id) NS_RETURNS_RETAINED;

static NS_RETURNS_RETAINED id
new_decorate(id self, SEL cmd, id request)
{
	id made = old_decorate(self, cmd, request);

	if ([made isKindOfClass:[NSMutableURLRequest class]] && [made respondsToSelector:@selector(setAssumesHTTP3Capable:)]) {
		static atomic_flag told = ATOMIC_FLAG_INIT;

		[(NSMutableURLRequest *)made setAssumesHTTP3Capable:NO];
		if (!atomic_flag_test_and_set(&told)) {
			say("requests go without HTTP/3");
		}
	}
	return made;
}

/* ---- */

#define ACD_TYPES       "v64@0:8@16@24@32@40@48^@56"
#define CDP(sel, types, new, old)       { "CDPDClientHandler", sel, false, types, (IMP)new, (IMP *)&old, false }

static struct hook akd_hooks[] = {
	{ "AAFKeychainItemDescriptor", "_keychainAccessibleWithAccessible:", false, "@24@0:8Q16", (IMP)new_class_aaf,
	  (IMP *)&old_class_aaf, false },
	{ "AKKeychainItemDescriptor", "_keychainAccessibleWithAccessible:", false, "@24@0:8Q16", (IMP)new_class_ak,
	  (IMP *)&old_class_ak, false },
	{ 0 }
};

static struct hook accountsd_hooks[] = {
	{ "ACDKeychain", "_passwordForServiceName:username:accessGroup:checkInKeybag:options:error:", true,
	  "@60@0:8@16@24@32B40@44^@52", (IMP)new_password, (IMP *)&old_password, false },
	{ "ACDKeychain", "removeItemForServiceName:username:accessGroup:options:error:", true, "B56@0:8@16@24@32@40^@48",
	  (IMP)new_remove, (IMP *)&old_remove, false },
	{ "ACDKeychain", "addItemWithServiceName:username:accessGroup:passwordData:options:error:", true, ACD_TYPES,
	  (IMP)new_add, (IMP *)&old_add, false },
	{ "ACDKeychain", "updateItemForServiceName:username:accessGroup:newValues:options:error:", true, ACD_TYPES,
	  (IMP)new_update, (IMP *)&old_update, false },
	{ 0 }
};

static struct hook cdpd_hooks[] = {
	CDP("handleCloudDataProtectionStateWithContext:uiProvider:completion:", "v40@0:8@16@24@?32", new_handle, old_handle),
	CDP("repairCloudDataProtectionStateWithContext:uiProvider:completion:", "v40@0:8@16@24@?32", new_repair_cdp,
	    old_repair_cdp),
	CDP("repairPDPStateWithContext:uiProvider:completion:", "v40@0:8@16@24@?32", new_repair_pdp, old_repair_pdp),
	CDP("shouldPerformRepairForContext:forceFetch:completion:", "v36@0:8@16B24@?28", new_should, old_should),
	CDP("shouldPerformAuthenticatedRepairForContext:forceFetch:completion:", "v36@0:8@16B24@?28", new_should_auth,
	    old_should_auth),
	CDP("shouldPerformSilentEscrowRecordRepairWithContext:usingCache:completion:", "Vv36@0:8@16B24@?28",
	    new_should_escrow, old_should_escrow),
	CDP("postFollowUpWithContext:completion:", "v32@0:8@16@?24", new_followup, old_followup),
	{ "CDPDStateMachine", "shouldAllowCDPEnrollment", false, "B16@0:8", (IMP)new_allow_enroll, (IMP *)&old_allow_enroll,
	  false },
	{ 0 }
};

static struct hook cloudd_hooks[] = {
	{ "C2RequestOptions", "copyAndDecorateRequest:", false, "@24@0:8@16", (IMP)new_decorate, (IMP *)&old_decorate, false },
	{ 0 }
};

static struct hook *wanted;

/* what can be put in now is; false while a class is not there yet */
static bool
put_in(void)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	bool all = true;

	pthread_mutex_lock(&lock);
	for (struct hook *h = wanted; h->class_name != NULL; h++) {
		Class cls, super;
		SEL sel;
		Method m;

		if (h->done) {
			continue;
		}
		cls = objc_getClass(h->class_name);
		if (cls == Nil) {
			all = false;
			continue;
		}
		h->done = true;
		if (h->class_method) {
			cls = object_getClass(cls);
		}
		sel = sel_registerName(h->selector);
		super = class_getSuperclass(cls);
		m = class_getInstanceMethod(cls, sel);
		if (m == NULL || (super != Nil && m == class_getInstanceMethod(super, sel)) ||
		    method_getTypeEncoding(m) == NULL || strcmp(method_getTypeEncoding(m), h->types) != 0) {
			say("NOT this system's %s %s: left alone", h->class_name, h->selector);
			continue;
		}
		*h->original = method_getImplementation(m);
		method_setImplementation(m, h->replacement);
		say("%s %s taken", h->class_name, h->selector);
	}
	pthread_mutex_unlock(&lock);
	return all;
}

static void
image_in(const struct mach_header *header)
{
	(void)header;
	(void)put_in();
}

__attribute__((constructor))
static void
applecompat_init(void)
{
	const char *me = getprogname();

	if (me == NULL) {
		return;
	}
	bool all_on = !auth_master_disabled() &&
	    (boot_arg_one("apple_auth") || boot_arg_one("apple_icloud") || auth_master_enabled());

	if (strcmp(me, "akd") == 0 && (all_on || boot_arg_one("apple_kc"))) {
		wanted = akd_hooks;
	} else if (strcmp(me, "accountsd") == 0 && (all_on || boot_arg_one("apple_kc"))) {
		wanted = accountsd_hooks;
	} else if (strcmp(me, "cdpd") == 0 && (all_on || boot_arg_one("apple_cdp"))) {
		wanted = cdpd_hooks;
	} else if (strcmp(me, "cloudd") == 0 && (all_on || boot_arg_one("apple_h3"))) {
		wanted = cloudd_hooks;
	} else {
		return;
	}
	if (!put_in()) {
		objc_addLoadImageFunc(image_in);        /* (called for every image already in, too) */
	}
}
