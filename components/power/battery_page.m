/*
 * libhakios-battery.dylib (2026-12-22, iOS 27, 24A437): what Settings > Battery needs to have its answer. Inserted into
 * PerfPowerServices, powerlogHelperd and Preferences (etc/inject.conf); does nothing without its boot-args.
 *
 * How the page works (read from the code): Settings (BatteryUsageUI.bundle) asks powerlogHelperd ("BatteryQueryForResponderService"),
 * which reads the power log's database (CurrentPowerlog.PLSQL). It only reads it, and ends itself when it is not there. It is written by
 * PerfPowerServices, which this kernel refuses to start (boot-arg exec_deny's default) as it kept a core busy for ever. So Settings gets
 * no answer, and its code leaves the spinner where it is when the answer is nil.
 *
 * Why it kept a core busy: -[PLSMCMetricsAgent initOperatorDependancies] asks the SMC for the names of all its keys: getAllKeys goes on
 * from index to index until the SMC says "no such key" (-4). There is no SMC here, so each time the answer is "no connection" (-1).
 *
 *   powerlog=1     the power log runs (the kernel lets it start, "jbsetup job" hands launchd its job). Here, in PerfPowerServices:
 *                  the SMC's agent is off while there is no AppleSMC service. A thread looks at the process's CPU time: a core taken
 *                  for 30 s is told with the busiest thread's stack; for 90 s, the process is ended (launchd waits two minutes then).
 *                  In all three, what happens is told on /dev/console, "hakios-battery: ..." (numbers only: nothing of what is asked)
 *   batthealth=1   Settings > Battery > Battery Health with what is measured: this board has no Apple battery verification chip, and
 *                  the fuel gauge has no date of manufacture that powerd can read. Apple's code gives up the whole page for want of
 *                  the date, or waits for ever for a verification chip's word. Here the dates are left unknown (the page has the word),
 *                  and with no verification chip in the registry genuineBatteryStatusForPackIndex: returns 0 (the page's own value for
 *                  devices without battery auth, rather than 1 genuine or 2 not verified). The capacity and the cycles are powerd's,
 *                  from the gauge (drivers/iokit/BoardBattery.cpp, same boot-arg). powerd's word for the pack's state is -1 while the
 *                  chip has not spoken, and the page waits for another: with no chip in the registry it is told 0 (normal, matching
 *                  powerd's own serviceStatePackGet: once the waiting-for-chip flag bit 0x800000 is disregarded). The last thing the
 *                  page waits for is the performance management's state, which thermalmonitord posts from an iPhone's battery
 *                  history: nobody posts it here (0, for ever). It is told 4, the page's word for a phone without that switch.
 */
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define STRIP(a)        ((a) & 0x0000007fffffffffULL)
#define LOOK_SECONDS    5
#define BUSY_PERCENT    80
#define TELL_AFTER      30
#define END_AFTER       90
#define DEPTH           24

static bool powerlog, health;
static int console = -1;

static void __attribute__((format(printf, 1, 2)))
say(const char *format, ...)
{
	char line[700];
	int n = snprintf(line, sizeof(line), "hakios-battery: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n++] = '\n';
	if (console < 0) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	}
	if (console >= 0) {
		(void)write(console, line, (size_t)n);
	}
}

static long
now_ms(void)
{
	return (long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000);
}

/* a boot-arg of that name is there, with any value (jbsetup hands the job over only for powerlog=1) */
static bool
boot_arg(const char *args, const char *name)
{
	size_t length = strlen(name);

	for (const char *at = args; (at = strstr(at, name)) != NULL; at += length) {
		if ((at == args || at[-1] == ' ') && at[length] == '=') {
			return true;
		}
	}
	return false;
}

/* CLASS's method NAME (a class method with META) in place of the one it has or inherits, which is given back; NULL: not done */
static IMP
replace(Class class, const char *name, bool meta, const char *types, id block)
{
	SEL selector = sel_registerName(name);
	Method method = class == Nil ? NULL : meta ? class_getClassMethod(class, selector) : class_getInstanceMethod(class, selector);
	IMP before;

	if (method == NULL || strncmp(method_getTypeEncoding(method), types, strlen(types)) != 0) {
		say("%s %s is not what it was read as (%s): left alone", class == Nil ? "no class for" : class_getName(class), name,
		    method == NULL ? "none" : method_getTypeEncoding(method));
		return NULL;
	}
	before = method_getImplementation(method);
	(void)class_replaceMethod(meta ? object_getClass(class) : class, selector, imp_implementationWithBlock(block), method_getTypeEncoding(method));
	return before;
}

static long long
database_size(void)
{
	Class utilities = objc_getClass("PLUtilities");
	struct stat s;
	NSString *path;

	if (utilities == Nil || ![utilities respondsToSelector:sel_registerName("containerPath")]) {
		return -2;
	}
	path = ((id (*)(id, SEL))objc_msgSend)(utilities, sel_registerName("containerPath"));
	path = [path stringByAppendingString:@"/Library/BatteryLife/CurrentPowerlog.PLSQL"];
	return path != nil && stat(path.fileSystemRepresentation, &s) == 0 ? (long long)s.st_size : -1;
}

/* why there is no database, when there is none: the folder it belongs in, without its path */
static const char *
database_folder(void)
{
	Class utilities = objc_getClass("PLUtilities");
	NSString *path;
	struct stat s;

	if (utilities == Nil || ![utilities respondsToSelector:sel_registerName("containerPath")] ||
	    (path = ((id (*)(id, SEL))objc_msgSend)(utilities, sel_registerName("containerPath"))) == nil) {
		return "no container";
	}
	if (stat(path.fileSystemRepresentation, &s) != 0) {
		return "the container is not there";
	}
	path = [path stringByAppendingString:@"/Library/BatteryLife"];
	if (stat(path.fileSystemRepresentation, &s) != 0) {
		return "no folder in the container";
	}
	return access(path.fileSystemRepresentation, W_OK) == 0 ? "the folder can be written" : "the folder can NOT be written";
}

/* the busiest thread */

static uint64_t
thread_us(thread_t thread)
{
	struct thread_basic_info info;
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;

	if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS) {
		return 0;
	}
	return (uint64_t)(info.user_time.seconds + info.system_time.seconds) * 1000000 +
	    (uint64_t)(info.user_time.microseconds + info.system_time.microseconds);
}

/* nothing that takes a lock between the suspend and the resume: only system calls (the stack is read through the kernel) */
static int
walk(thread_t thread, uint64_t *pcs)
{
	arm_thread_state64_t ts;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	int n = 0;

	if (thread_suspend(thread) != KERN_SUCCESS) {
		return 0;
	}
	if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&ts, &count) == KERN_SUCCESS) {
		uint64_t fp = STRIP((uint64_t)arm_thread_state64_get_fp(ts));

		pcs[n++] = STRIP((uint64_t)arm_thread_state64_get_pc(ts));
		while (n < DEPTH && fp != 0 && (fp & 7) == 0) {
			uint64_t frame[2] = { 0, 0 };
			vm_size_t got = 0;

			if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)frame, &got) != KERN_SUCCESS ||
			    got != sizeof(frame) || STRIP(frame[1]) == 0) {
				break;
			}
			pcs[n++] = STRIP(frame[1]);
			if (STRIP(frame[0]) <= fp) {
				break;
			}
			fp = STRIP(frame[0]);
		}
	}
	(void)thread_resume(thread);
	return n;
}

static void
tell_busiest(void)
{
	thread_act_array_t threads;
	mach_msg_type_number_t count = 0;
	uint64_t before[64], most = 0, pcs[DEPTH];
	mach_msg_type_number_t busiest = 0;

	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
		return;
	}
	for (mach_msg_type_number_t i = 0; i < count && i < 64; i++) {
		before[i] = thread_us(threads[i]);
	}
	usleep(500000);
	for (mach_msg_type_number_t i = 0; i < count && i < 64; i++) {
		uint64_t took = thread_us(threads[i]) - before[i];

		if (took > most && threads[i] != pthread_mach_thread_np(pthread_self())) {
			most = took;
			busiest = i;
		}
	}
	/* (three looks: a loop shows as the frames that stay) */
	for (int look = 0; most != 0 && look < 3; look++) {
		int n = walk(threads[busiest], pcs);
		char line[620];
		int used = 0;

		for (int i = 0; i < n && used < (int)sizeof(line) - 1; i++) {
			Dl_info info;
			const char *image = NULL;

			if (dladdr((void *)pcs[i], &info) != 0 && info.dli_fname != NULL) {
				image = strrchr(info.dli_fname, '/');
			}
			if (image != NULL) {
				used += snprintf(line + used, sizeof(line) - (size_t)used, " < %.24s+%#llx", image + 1, pcs[i] - (uint64_t)info.dli_fbase);
			} else {
				used += snprintf(line + used, sizeof(line) - (size_t)used, " < %#llx", pcs[i]);
			}
		}
		if (n > 0) {
			say("busy: %llu %% of a core in one thread:%s", most / 5000, line);
		}
		usleep(200000);
	}
	for (mach_msg_type_number_t i = 0; i < count; i++) {
		(void)mach_port_deallocate(mach_task_self(), threads[i]);
	}
	(void)vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
}

static void *
look_at_the_cpu(__unused void *none)
{
	long at = now_ms(), told_at = 0;
	uint64_t used = 0;
	int busy = 0;
	bool told = false;

	pthread_setname_np("hakios-battery");
	for (;;) {
		struct rusage r;
		uint64_t took;
		long now, percent;

		sleep(LOOK_SECONDS);
		if (getrusage(RUSAGE_SELF, &r) != 0) {
			return NULL;
		}
		now = now_ms();
		took = (uint64_t)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000 + (uint64_t)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1000;
		percent = now > at ? (long)(took - used) * 100 / (now - at) : 0;
		used = took;
		at = now;
		busy = percent >= BUSY_PERCENT ? busy + LOOK_SECONDS : 0;
		if (busy == 0) {
			told = false;
		}
		if (told_at == 0 || now - told_at >= 60000) {
			if (told_at == 0 || percent >= 10) {
				say("%ld %% of a core, %llu ms in all; database %lld bytes", percent, used, database_size());
			}
			told_at = now;
		}
		if (busy >= TELL_AFTER && !told) {
			told = true;
			tell_busiest();
		}
		if (busy >= END_AFTER) {
			say("a core kept busy for %d s: ended (again in two minutes; boot without powerlog= to be rid of it)", busy);
			_exit(1);
		}
	}
}

/* PerfPowerServices and powerlogHelperd: how the start goes, and why it ends */
static void
follow_the_core(void)
{
	SEL start = sel_registerName("startCore"), end = sel_registerName("exitWithReason:action:"), locked = sel_registerName("storageLocked");
	__block IMP start_before = NULL, end_before = NULL;

	start_before = replace(objc_getClass("PowerlogCore"), "startCore", false, "v", ^(id core) {
		long began = now_ms();
		id storage = nil;

		say("startCore begins; database %lld bytes", database_size());
		((void (*)(id, SEL))start_before)(core, start);
		if ([core respondsToSelector:sel_registerName("storage")]) {
			storage = ((id (*)(id, SEL))objc_msgSend)(core, sel_registerName("storage"));
		}
		say("startCore done in %ld ms; %s; storage %s; database %lld bytes", now_ms() - began, database_folder(), storage == nil ? "none" :
		    [storage respondsToSelector:locked] && ((BOOL (*)(id, SEL))objc_msgSend)(storage, locked) ? "locked (keybag)" : "open", database_size());
	});
	end_before = replace(objc_getClass("PLUtilities"), "exitWithReason:action:", true, "v", ^(id utilities, short reason, short action) {
		say("ends itself: reason %d, action %d; database %lld bytes", reason, action, database_size());
		((void (*)(id, SEL, short, short))end_before)(utilities, end, reason, action);
	});
}

static bool
there_is_an_smc(void)
{
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));

	if (service != IO_OBJECT_NULL) {
		IOObjectRelease(service);
		return true;
	}
	return false;
}

static void
in_the_power_log(void)
{
	pthread_attr_t attributes;
	pthread_t thread;

	if (!there_is_an_smc()) {
		Class smc = objc_getClass("PLSMCMetricsAgent");
		IMP off = replace(smc, "isEnabled", true, "B", ^BOOL (__unused id class) {
			return NO;
		});
		/* (and should it be made all the same: no keys, not a search without an end) */
		IMP none = replace(smc, "getAllKeys", false, "@", ^id (__unused id agent) {
			say("the SMC's keys were asked for: none");
			return [NSSet set];
		});

		say("no SMC here: its agent is %s, its keys are %s", off != NULL ? "off" : "NOT off", none != NULL ? "none" : "NOT none");
		if (off == NULL && none == NULL) {
			/* it would only spin */
			say("ended: it would search the SMC's keys for ever");
			_exit(1);
		}
	}
	follow_the_core();
	pthread_attr_init(&attributes);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	(void)pthread_create(&thread, &attributes, look_at_the_cpu, NULL);
	pthread_attr_destroy(&attributes);
}

/* powerlogHelperd: Settings' question comes, and its answer goes */
static void
in_the_helper(void)
{
	Class responder = objc_getClass("PLBatteryUIResponderService");
	SEL configure = sel_registerName("configure:"), result = sel_registerName("result");
	__block IMP configure_before = NULL, result_before = NULL;
	__block long asked_at = 0;

	say("started; database %lld bytes%s", database_size(), database_size() == -1 ? " (none: it will end itself, and Settings has no answer)" : "");
	follow_the_core();
	configure_before = replace(responder, "configure:", false, "v", ^(id service, id payload) {
		asked_at = now_ms();
		say("the battery page asks: %lu things", [payload respondsToSelector:@selector(count)] ? (unsigned long)[payload count] : 0ul);
		((void (*)(id, SEL, id))configure_before)(service, configure, payload);
	});
	result_before = replace(responder, "result", false, "@", ^id (id service) {
		NSDictionary *answer = ((id (*)(id, SEL))result_before)(service, result);
		bool dictionary = [answer isKindOfClass:[NSDictionary class]];

		say("answered in %ld ms: %lu things, %s version", now_ms() - asked_at, dictionary ? (unsigned long)answer.count : 0ul,
		    dictionary && answer[@"PLBatteryUIXPCVersionKey"] != nil ? "with its" : "WITHOUT a");
		return answer;
	});
}

/* Settings */

static __thread bool no_date;                   /* the battery being read has no date of manufacture, or of first use */

static void
follow_the_page(void)
{
	SEL run = sel_registerName("runQuery"), all = sel_registerName("main");
	__block IMP run_before = NULL, all_before = NULL;
	SEL answer_of = sel_registerName("queryResult");

	all_before = replace(objc_getClass("QueryOperations"), "main", false, "v", ^(id operation) {
		long began = now_ms();

		say("the page's question begins");
		((void (*)(id, SEL))all_before)(operation, all);
		say("the page's question is over after %ld ms", now_ms() - began);
	});
	/* (it returns nothing: the answer is left in the model) */
	run_before = replace(objc_getClass("PLBatteryUIBackendModel"), "runQuery", false, "v", ^(id model) {
		long began = now_ms();
		id answer = nil;

		((void (*)(id, SEL))run_before)(model, run);
		if ([model respondsToSelector:answer_of]) {
			answer = ((id (*)(id, SEL))objc_msgSend)(model, answer_of);
		}
		say("asked the power log: %s after %ld ms, %lu things", answer == nil ? "NO ANSWER" : "answered", now_ms() - began,
		    [answer respondsToSelector:@selector(count)] ? (unsigned long)[answer count] : 0ul);
	});
}

/* no driver of a verification chip in the registry: none will ever speak (the two the page looks for) */
static bool
no_chip(void)
{
	static const char *const names[] = { "AppleBatteryAuth", "AppleAuthCPRelay" };
	static atomic_int known;                /* 1: none, 2: there is one */

	if (atomic_load(&known) == 0) {
		int found = 1;

		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(names[i]));

			if (service != IO_OBJECT_NULL) {
				IOObjectRelease(service);
				found = 2;
			}
		}
		atomic_store(&known, found);
	}
	return atomic_load(&known) == 1;
}

#define STATE           @"Battery Service State"
#define NOT_SPOKEN      (-1)                    /* powerd: the chip has not spoken yet */
#define NO_AUTH_CHIP    0                       /* BatteryUsageUI: device has no battery verification chip (1 genuine, 2 unverified) */
#define NORMAL_STATE    0                       /* powerd: normal service state (matches serviceStatePackGet: without bit 23) */
#define NO_SWITCH       4                       /* the page: a phone whose performance management has no switch */

/* the pack as powerd told it, but for the state above */
static NSDictionary *
with_a_state(NSDictionary *source)
{
	NSDictionary *told = source[@"BatteryHealth"];
	NSMutableDictionary *mended, *whole;

	if (![told isKindOfClass:[NSDictionary class]] || ![told[STATE] isKindOfClass:[NSNumber class]] ||
	    [told[STATE] intValue] != NOT_SPOKEN || !no_chip()) {
		return source;
	}
	mended = [told mutableCopy];
	mended[STATE] = @(NORMAL_STATE);
	whole = [source mutableCopy];
	whole[@"BatteryHealth"] = mended;
	return whole;
}

static void
mend_the_health(void)
{
	Class information = objc_getClass("BatteryHealthUIInformation");
	SEL state = sel_registerName("overallServiceState"), unavailable = sel_registerName("batteryDataUnavailable"),
	    management = sel_registerName("getManagementState");
	__block IMP state_before = NULL, unavailable_before = NULL, management_before = NULL;
	__block atomic_int waited = 0;
	Class pack = objc_getClass("BatteryHealthUIPackInformation");
	SEL limit = sel_registerName("hasFixedChargingLimit"), genuine = sel_registerName("genuineBatteryStatusForPackIndex:"),
	    make = sel_registerName("packInformationWithPowerSourceInformation:");
	Ivar cycles = pack == Nil ? NULL : class_getInstanceVariable(pack, "_cycleCount");
	__block IMP limit_before = NULL, genuine_before = NULL, make_before = NULL;
	__block atomic_int told = 0;

	limit_before = replace(objc_getClass("PLGestaltUtilities"), "hasFixedChargingLimit", true, "B", ^BOOL (id class) {
		return no_date ? NO : ((BOOL (*)(id, SEL))limit_before)(class, limit);
	});
	/* -1: waiting for auth chip; 0: device has no auth chip; 1: genuine; 2: not verified */
	genuine_before = replace(pack, "genuineBatteryStatusForPackIndex:", true, "i", ^int (id class, unsigned long index) {
		int status = ((int (*)(id, SEL, unsigned long))genuine_before)(class, genuine, index);

		return status == -1 && no_chip() ? NO_AUTH_CHIP : status;
	});
	state_before = replace(information, "overallServiceState", false, "i", ^int (id it) {
		int before = ((int (*)(id, SEL))state_before)(it, state);

		return before == NOT_SPOKEN && no_chip() ? NORMAL_STATE : before;
	});
	/* 0: thermalmonitord has not posted a state (1 off, 2 applied, 3 switched off by hand, 4 no such switch) */
	management_before = replace(information, "getManagementState", true, "q", ^long long (id class) {
		long long before = ((long long (*)(id, SEL))management_before)(class, management);

		return before == 0 ? NO_SWITCH : before;
	});
	/* the page's question whether it turns on: with what it is made from (management 0 or no pack is "yes" too) */
	unavailable_before = replace(information, "batteryDataUnavailable", false, "B", ^BOOL (id it) {
		BOOL answer = ((BOOL (*)(id, SEL))unavailable_before)(it, unavailable);

		if (atomic_fetch_add(&waited, 1) < 6) {
			say("the health page %s; state %d, management %d", answer ? "WAITS for data" : "has its data",
			    ((int (*)(id, SEL))objc_msgSend)(it, state),
			    [information respondsToSelector:management] ? ((int (*)(id, SEL))objc_msgSend)(information, management) : -1);
		}
		return answer;
	});
	make_before = replace(pack, "packInformationWithPowerSourceInformation:", true, "@", ^id (id class, NSDictionary *source) {
		NSNumber *count = [source isKindOfClass:[NSDictionary class]] ? source[@"Cycle count"] : nil;
		NSDictionary *told_health = [source isKindOfClass:[NSDictionary class]] ? source[@"BatteryHealth"] : nil;
		id made;

		no_date = [source isKindOfClass:[NSDictionary class]] && (source[@"Date of manufacture"] == nil || source[@"Date of first use"] == nil);
		made = ((id (*)(id, SEL, id))make_before)(class, make, [source isKindOfClass:[NSDictionary class]] ? with_a_state(source) : source);
		if (made != nil && no_date && cycles != NULL && ivar_getTypeEncoding(cycles)[0] == 'q' && [count isKindOfClass:[NSNumber class]] &&
		    count.integerValue > 0) {
			*(long long *)((char *)(__bridge void *)made + ivar_getOffset(cycles)) = count.longLongValue;
		}
		if (atomic_fetch_add(&told, 1) < 4) {
			if (![told_health isKindOfClass:[NSDictionary class]]) {
				say("the battery's health: %s; powerd told NO health for the pack; %d cycles", made != nil ? "made" : "NOT made", count.intValue);
			} else {
				say("the battery's health: %s; powerd told capacity %d %%, state %d, flags %#llx; %d cycles%s", made != nil ? "made" : "NOT made",
				    [told_health[@"Maximum Capacity Percent"] intValue], [told_health[STATE] intValue],
				    [told_health[@"Battery Service Flags"] unsignedLongLongValue], count.intValue, no_date ? ", no dates" : "");
			}
		}
		no_date = false;
		return made;
	});
}

/* once the page's bundle is there: Settings loads it when the page is first opened */
static void
page_loaded(void)
{
	static atomic_bool done;

	if (atomic_load(&done) || objc_getClass("QueryOperations") == Nil || atomic_exchange(&done, true)) {
		return;
	}
	say("the battery page is loaded");
	if (powerlog) {
		follow_the_page();
	}
	if (health) {
		mend_the_health();
	}
}

/* Settings starts the page's first question in the same turn that loads the bundle, before the main thread's next: looked at with
 * each operation put in a queue as well (once loaded, page_loaded() is a look at a flag) */
static void
watch_the_queues(void)
{
	SEL add = sel_registerName("addOperation:");
	__block IMP add_before = NULL;

	add_before = replace([NSOperationQueue class], "addOperation:", false, "v", ^(id queue, id operation) {
		page_loaded();
		((void (*)(id, SEL, id))add_before)(queue, add, operation);
	});
}

static void
image_added(const struct mach_header *header, __unused intptr_t slide)
{
	Dl_info info;

	page_loaded();
	/* (told of an image before its classes are known: looked at again at the main thread's next turn) */
	if (dladdr(header, &info) != 0 && info.dli_fname != NULL && strstr(info.dli_fname, "/BatteryUsageUI.bundle/") != NULL) {
		dispatch_async(dispatch_get_main_queue(), ^{
			page_loaded();
		});
	}
}

__attribute__((constructor)) static void
battery_start(void)
{
	char args[2048];
	size_t size = sizeof(args) - 1;
	const char *me = getprogname();

	if (me == NULL || sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return;
	}
	args[size < sizeof(args) ? size : sizeof(args) - 1] = '\0';
	powerlog = boot_arg(args, "powerlog");
	health = boot_arg(args, "batthealth");
	if (powerlog && strcmp(me, "PerfPowerServices") == 0) {
		in_the_power_log();
	} else if (powerlog && strcmp(me, "powerlogHelperd") == 0) {
		in_the_helper();
	} else if ((powerlog || health) && strcmp(me, "Preferences") == 0) {
		watch_the_queues();
		_dyld_register_func_for_add_image(image_added);
	}
}
