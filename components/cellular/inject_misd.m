/*
 * libhakios-misd.dylib, injected into misd (etc/inject.conf): Personal Hotspot over the kernel's cellular data, boot-arg hotspot.
 *
 * misd is Apple's own hotspot: its bridge, addresses, DHCP, DNS and NAT are used as they are. What it cannot do here is ask
 * CoreTelephony, for no CommCenter answers: whether the carrier allows a hotspot, whether mobile data is on, and to bring up the
 * hotspot's data connection. So it stays in its RESET state and Settings' switch does nothing. Its one class that asks
 * (misCTClientSharedInstance) is answered here instead, from the kernel's modem (drivers/board/mpss.c):
 *   -getTetheringStatus:   allowed and signed in; the connection as it is
 *   -isDataPlanEnabled:    kern.hakios.cellular_mode: neither mobile data off nor airplane mode
 *   -activateTethering:    the phone's one data session serves the hotspot too: "active" on en1 is told as soon as
 *                          kern.hakios.cellular_data says that it is up, and again whenever it goes or comes back
 * What a carrier's plan says about sharing is not known here: the SIM's owner has to know it.
 *
 * And bootpd, which hands out the addresses: misd "enables" Apple's job com.apple.bootpd, which the system image's jobs leave out
 * (no Mach service). It is given to launchd as the phone starts (root26-darwin.sh, jbsetup job) and stays enabled -- it
 * runs only once a client asks on its socket, and answers for what misd's own bootpd.plist names -- so misd's request is
 * answered as done.
 *
 * Without the boot-arg (kern.hakios.hotspot 0) nothing is changed. Lines on /dev/console: "hakios-misd: ...".
 * The offsets of nothing are used: the class, its methods and its variables by name (24A437), and not found is said.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define CELLULAR_IF     "en1"           /* the modem's interface (drivers/net/hakios_net.c) */
#define CLIENTS_MOST    5               /* drivers/board/hotspot_core.h: HOTSPOT_CLIENTS */

/* misd's own forms, from its methods' types */
struct connection {
	int state;                      /* 1 disconnected, 2 connecting, 3 active, 4 disconnecting */
	int pdp;                        /* -1: none */
	char name[16];
};
struct tethering {
	bool allowed, signed_in, available;
	unsigned most;
	struct connection connection;
};
_Static_assert(sizeof(struct connection) == 24 && sizeof(struct tethering) == 32, "misd's structures");
enum { EVENT_TETHERING = 1, EVENT_CONNECTION, EVENT_FAILED };
typedef void (*event_callback)(int event, const void *what, void *context);

static void
say(const char *format, ...)
{
	static int said;
	char line[400];
	int n = snprintf(line, sizeof(line), "hakios-misd: "), fd;
	va_list ap;

	if (said++ > 200) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static int
kernel_int(const char *name, int otherwise)
{
	int v = 0;
	size_t n = sizeof(v);

	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : otherwise;
}

static bool data_up(void) { return kernel_int("kern.hakios.cellular_data", 0) == 1; }
static bool data_wanted(void) { return kernel_int("kern.hakios.cellular_mode", 0) == 0; }

/* ---- on misd's own queue ---- */

static dispatch_queue_t queue;          /* the one it gives CoreTelephony for its answers */
static dispatch_source_t timer;
static __unsafe_unretained id asker;    /* the shared instance: it lives as long as misd */
static bool asked;                      /* the hotspot wants its connection */
static bool told_up;
static unsigned waited;
static ptrdiff_t callback_at, context_at;       /* its variables; 0: not found */

static void
fill(struct connection *c, bool up)
{
	memset(c, 0, sizeof(*c));
	c->state = up ? 3 : 1;
	c->pdp = up ? 1 : -1;
	if (up) {
		strlcpy(c->name, CELLULAR_IF, sizeof(c->name));
	}
}

static void
tell(int event, const void *what)
{
	event_callback callback = NULL;
	void *context = NULL;

	if (asker == nil || callback_at == 0 || context_at == 0) {
		return;
	}
	memcpy(&callback, (const char *)(__bridge const void *)asker + callback_at, sizeof(callback));
	memcpy(&context, (const char *)(__bridge const void *)asker + context_at, sizeof(context));
	if (callback != NULL) {
#if __has_feature(ptrauth_calls)
		/* (misd keeps it unsigned, as it was built) */
		callback = ptrauth_sign_unauthenticated(ptrauth_strip(callback, ptrauth_key_function_pointer), ptrauth_key_function_pointer, 0);
#endif
		callback(event, what, context);
	}
}

/* every second while the hotspot is wanted */
static void
look(void)
{
	bool up = data_up();
	struct connection c;

	if (!asked) {
		return;
	}
	if (up == told_up) {
		/* (a data session takes some seconds; one that does not come in a minute is a failure, as a carrier's refusal is) */
		if (!up && waited < 60 && ++waited == 60) {
			say("mobile data does not come up: the hotspot is told that it failed");
			tell(EVENT_FAILED, NULL);
		}
		return;
	}
	told_up = up;
	waited = 0;
	fill(&c, up);
	say("the hotspot's connection: %s", up ? "active on " CELLULAR_IF : "gone");
	tell(EVENT_CONNECTION, &c);
}

/* ---- the class's methods ---- */

static IMP theirs_register;

static int
my_status(id self, SEL sel, struct tethering *out)
{
	static int said = -1;
	bool up = asked && data_up();
	int now;

	(void)self;
	(void)sel;
	if (out == NULL) {
		return -1;
	}
	memset(out, 0, sizeof(*out));
	out->allowed = out->signed_in = true;
	out->available = data_wanted();
	out->most = CLIENTS_MOST;
	fill(&out->connection, up);
	now = out->available | up << 1;
	if (now != said) {
		said = now;
		say("may it be shared: yes; mobile data %s, the hotspot's connection %s", out->available ? "on" : "off", up ? "active" : "not active");
	}
	return 0;
}

static int
my_plan(id self, SEL sel, bool *out)
{
	(void)self;
	(void)sel;
	if (out != NULL) {
		*out = data_wanted();
	}
	return 0;
}

static int
my_activate(id self, SEL sel, BOOL on)
{
	(void)sel;
	say("the hotspot's connection is %s (mobile data is %s)", on ? "asked for" : "let go", data_up() ? "up" : "not up");
	asker = self;
	asked = on;
	told_up = false;
	waited = 0;
	if (queue == NULL) {
		return -1;
	}
	if (timer == NULL) {
		timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
		dispatch_source_set_event_handler(timer, ^{ look(); });
		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 10), NSEC_PER_SEC, NSEC_PER_SEC / 10);
		dispatch_resume(timer);
	} else if (on) {
		dispatch_async(queue, ^{ look(); });    /* (after misd has noted that it waits) */
	}
	return 0;
}

/* who is told: kept in its variables also where the connection to CommCenter could not be made */
static BOOL
my_register(id self, SEL sel, BOOL on, event_callback callback, void *context)
{
	BOOL done = ((BOOL (*)(id, SEL, BOOL, event_callback, void *))theirs_register)(self, sel, on, callback, context);

	asker = self;
	if (on && !done && callback_at != 0 && context_at != 0) {
		memcpy((char *)(__bridge void *)self + callback_at, &callback, sizeof(callback));
		memcpy((char *)(__bridge void *)self + context_at, &context, sizeof(context));
		say("no CommCenter to register with: registered here");
		done = YES;
	}
	return done;
}

static void my_dual(id self, SEL sel) { (void)self; (void)sel; }        /* (one data session, whichever SIM it is on: "no") */


static bool
hook(Class cls, const char *name, const char *types, IMP mine, IMP *was)
{
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;

	if (m == NULL || (types != NULL && strcmp(method_getTypeEncoding(m), types) != 0)) {
		say("-%s is %s: the hotspot stays unavailable", name, m == NULL ? "not there" : "of another form");
		return false;
	}
	if (was != NULL) {
		*was = method_getImplementation(m);
	}
	method_setImplementation(m, mine);
	return true;
}

/* ---- bootpd's job, and misd's queue ---- */

extern Boolean SMJobSetEnabled(CFStringRef domain, const void *authorization, CFStringRef label, Boolean enable, Boolean force,
    CFErrorRef *error) __attribute__((weak_import));

static bool ours;

static Boolean
my_job_enabled(CFStringRef domain, const void *authorization, CFStringRef label, Boolean enable, Boolean force, CFErrorRef *error)
{
	if (ours && label != NULL && CFEqual(label, CFSTR("com.apple.bootpd"))) {
		if (error != NULL) {
			*error = NULL;
		}
		say("bootpd: %s (its job is always there, and runs when a client asks)", enable ? "wanted" : "no longer wanted");
		return true;
	}
	return SMJobSetEnabled(domain, authorization, label, enable, force, error);
}

/* its queue: the one it hands to CoreTelephony, before anything of the class is asked */
extern void *_CTServerConnectionCreateOnTargetQueue(const void *allocator, const void *name, dispatch_queue_t on, const void *handler)
    __attribute__((weak_import));

static void *
my_connection(const void *allocator, const void *name, dispatch_queue_t on, const void *handler)
{
	if (ours && queue == NULL) {
		queue = on;
	}
	return _CTServerConnectionCreateOnTargetQueue(allocator, name, on, handler);
}

__attribute__((used)) static struct { const void *replacement, *replacee; } interposed[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)my_job_enabled, (const void *)SMJobSetEnabled },
	{ (const void *)my_connection, (const void *)_CTServerConnectionCreateOnTargetQueue },
};

__attribute__((constructor))
static void
hakios_misd_init(void)
{
	Class cls = objc_getClass("misCTClientSharedInstance");
	Ivar callback, context;

	if (kernel_int("kern.hakios.hotspot", 0) == 0) {
		return;
	}
	ours = true;
	callback = cls != Nil ? class_getInstanceVariable(cls, "_eventCallback") : NULL;
	context = cls != Nil ? class_getInstanceVariable(cls, "_eventCallbackArg") : NULL;
	callback_at = callback != NULL ? ivar_getOffset(callback) : 0;
	context_at = context != NULL ? ivar_getOffset(context) : 0;
	if (callback_at == 0 || context_at == 0) {
		say("misd's class is another one than 24A437's: the hotspot stays unavailable");
		return;
	}
	if (hook(cls, "registerCellularDataStatusNotification:callback:callbackArg:", "B36@0:8B16^?20^v28", (IMP)my_register, &theirs_register) &&
	    hook(cls, "activateTethering:", "i20@0:8B16", (IMP)my_activate, NULL) &&
	    hook(cls, "isDataPlanEnabled:", "i24@0:8^B16", (IMP)my_plan, NULL) &&
	    hook(cls, "_updateDualSimStatus", "v16@0:8", (IMP)my_dual, NULL) &&
	    hook(cls, "getTetheringStatus:", NULL, (IMP)my_status, NULL)) {
		say("Personal Hotspot is answered from the kernel's modem (mobile data %s)", data_up() ? "up" : "not up");
	}
}
