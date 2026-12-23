/*
 * libhakios-busy.dylib (2026-12-22, DIAGNOSTIC: does nothing without its boot-arg): what a process's MAIN THREAD does while
 * it is BUSY. The kernel's profiler (boot-arg prof=NAME) tells the instructions, not who called them; hangwatch.c looks when
 * the main queue does not answer, and an app that draws 15 frames a second and never lets a finger's move through does answer.
 *
 * boot-arg busy=NAME: in the process NAME, a thread looks once a second at how much of a CPU the main thread took. Three
 * seconds in a row above 60 %: 400 looks at its stack, 8 ms apart (suspended for the read, the frame chain walked), then
 *   "busy: NAME[PID] main thread P % of a CPU, K samples"
 *   "busy:   in N of K: IMAGE 0xUNSLID SYMBOL+OFF"      the functions most often anywhere on the stack
 *   "busy:   stack 1 (x of K): ... | ..."               the most common whole stacks, innermost first
 * (UNSLID = address - image slide.) At most 8 reports a process, 15 s apart.
 *
 * And what it asks of the network (a map that keeps loading): every NSURLSessionTask started, and how it stands 20 s later:
 *   "busy: asks N HOST/PATH"   "busy: asked N: state S status HTTP bytes B error ..."      (without the query; first 200)
 * And whether it scrolls: every 5 s with a finger down or a page moving,
 *   "busy: 5 s: main P %, touches T events E, scrolled N times (CLASS), gestures BEGAN/CHANGED/FAILED; threads NAME P %, ..."
 * so that a page that does not move is told apart: no touches come, or no scroll view takes them, or it is set and not drawn.
 * And, for the weather map that keeps loading, what becomes of its overlay's tiles (WeatherMaps' own tile overlay and its drawing):
 *   "busy: tile ..." asked for, loaded, cancelled, may it be drawn, drawn, with the ms since the process began;
 *   "busy: tiles at N ms: asked A loaded L cancelled C waiting W (the oldest) | taken T failed F | handed H | built B (canDrawKey yes Y
 *     no N) | runs R on QUEUE | seen S may M not N drawn D"      every 5 s while it changes: the road from WeatherMaps to the picture,
 *     a word a station (tell_tiles()). The first station that stays 0 is where it stops.
 *   "busy: clock: ..."  a 200 ms wait by the continuous clock, WeatherMaps' own wait before it loads a tile.
 *   "busy: says ..."    what the process's os_log says of the map; only with boot-arg exec_env=Weather:OS_ACTIVITY_DT_MODE=1 beside.
 * Log only: nothing is changed in the process.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <CoreGraphics/CGGeometry.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

extern int proc_name(int pid, void *buf, uint32_t size);

#define STRIP(a)        ((a) & 0x0000007fffffffffULL)
#define DEPTH           64
#define SAMPLES         400
#define SAMPLE_US       8000
#define BUSY_PERCENT    60
#define BUSY_SECONDS    3
#define REPORTS         8
#define FRAMES_TOLD     45
#define STACKS_TOLD     3

static int console = -1;
static char me[64];
static thread_t main_thread = MACH_PORT_NULL;
static uint64_t stack_low, stack_high;

static void
say(const char *fmt, ...)
{
	char line[900];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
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

/* ms since the process began (since this library's constructor) */
static long
now_ms(void)
{
	static uint64_t start;

	if (start == 0) {
		start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	}
	return (long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000000);
}

static void
where(uint64_t pc, char *out, size_t size)
{
	Dl_info info;
	const char *image;
	intptr_t slide = 0;

	if (pc == 0 || !dladdr((void *)pc, &info) || info.dli_fname == NULL) {
		snprintf(out, size, "0x%llx", (unsigned long long)pc);
		return;
	}
	image = strrchr(info.dli_fname, '/');
	image = image ? image + 1 : info.dli_fname;
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		if ((const void *)_dyld_get_image_header(i) == info.dli_fbase) {
			slide = _dyld_get_image_vmaddr_slide(i);
			break;
		}
	}
	snprintf(out, size, "%.28s 0x%llx %.70s+%llu", image, (unsigned long long)(pc - (uint64_t)slide),
	    info.dli_sname ? info.dli_sname : "?", (unsigned long long)(pc - (uint64_t)info.dli_saddr));
}

/*
 * The main thread's frames. Nothing may be called between the suspend and the resume that takes a lock the main thread could
 * hold (malloc, dyld, pthread): only system calls and reads of its stack, whose bounds are known since the start.
 */
static int
walk(uint64_t *pcs)
{
	arm_thread_state64_t ts;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	int n = 0;

	if (thread_suspend(main_thread) != KERN_SUCCESS) {
		return 0;
	}
	if (thread_get_state(main_thread, ARM_THREAD_STATE64, (thread_state_t)&ts, &count) == KERN_SUCCESS) {
		uint64_t fp = STRIP((uint64_t)arm_thread_state64_get_fp(ts));

		pcs[n++] = STRIP((uint64_t)arm_thread_state64_get_pc(ts));
		pcs[n++] = STRIP((uint64_t)arm_thread_state64_get_lr(ts));
		while (n < DEPTH && (fp & 7) == 0 && fp >= stack_low && fp + 16 <= stack_high) {
			uint64_t next = STRIP(((uint64_t *)fp)[0]), back = STRIP(((uint64_t *)fp)[1]);

			if (back == 0) {
				break;
			}
			pcs[n++] = back;
			if (next <= fp) {
				break;
			}
			fp = next;
		}
	}
	thread_resume(main_thread);
	return n;
}

static double
main_cpu(void)
{
	struct thread_basic_info info;
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;

	if (thread_info(main_thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS) {
		return 0;
	}
	return info.user_time.seconds + info.system_time.seconds +
	    (info.user_time.microseconds + info.system_time.microseconds) / 1e6;
}

static uint64_t samples[SAMPLES][DEPTH];
static int depths[SAMPLES];

struct frame {
	uint64_t function;      /* (its symbol's address; the pc itself where dladdr knows none) */
	uint64_t pc;            /* one of the places in it */
	int in;                 /* how many samples have it */
	int last;               /* the last sample that had it: one that calls itself counts once */
};
static struct frame frames[4096];

static int
by_count(const void *a, const void *b)
{
	return ((const struct frame *)b)->in - ((const struct frame *)a)->in;
}

static void
tell(int percent)
{
	int known = 0, group[SAMPLES], members[SAMPLES], groups = 0;
	char one[160];

	say("busy: %s[%d] main thread %d %% of a CPU, %d samples", me, getpid(), percent, SAMPLES);
	for (int s = 0; s < SAMPLES; s++) {
		for (int d = 0; d < depths[s]; d++) {
			uint64_t pc = samples[s][d], function = pc;
			Dl_info info;
			int f;

			if (dladdr((void *)pc, &info) && info.dli_saddr != NULL) {
				function = (uint64_t)info.dli_saddr;
			}
			for (f = 0; f < known && frames[f].function != function; f++) {
			}
			if (f == known) {
				if (known == (int)(sizeof(frames) / sizeof(frames[0]))) {
					continue;
				}
				frames[known++] = (struct frame){ .function = function, .pc = pc, .in = 0, .last = -1 };
			}
			if (frames[f].last != s) {
				frames[f].last = s;
				frames[f].in++;
			}
		}
	}
	qsort(frames, (size_t)known, sizeof(frames[0]), by_count);
	for (int f = 0; f < known && f < FRAMES_TOLD; f++) {
		where(frames[f].pc, one, sizeof(one));
		say("busy:   in %d of %d: %s", frames[f].in, SAMPLES, one);
	}
	for (int s = 0; s < SAMPLES; s++) {
		int g;

		for (g = 0; g < groups; g++) {
			if (depths[group[g]] == depths[s] &&
			    memcmp(&samples[group[g]][2], &samples[s][2], sizeof(uint64_t) * (size_t)(depths[s] > 2 ? depths[s] - 2 : 0)) == 0) {
				break;
			}
		}
		if (g == groups) {
			group[groups] = s;
			members[groups++] = 0;
		}
		members[g]++;
	}
	for (int told = 0; told < STACKS_TOLD; told++) {
		int best = -1, r;
		char line[800];
		size_t used;

		for (int g = 0; g < groups; g++) {
			if (members[g] > 0 && (best < 0 || members[g] > members[best])) {
				best = g;
			}
		}
		if (best < 0) {
			break;
		}
		r = group[best];
		used = (size_t)snprintf(line, sizeof(line), "busy:   stack %d (%d of %d, %d frames):", told + 1, members[best], SAMPLES,
		    depths[r]);
		for (int d = 0; d < depths[r]; d++) {
			where(samples[r][d], one, sizeof(one));
			if (used + strlen(one) + 4 >= sizeof(line)) {
				say("%s", line);
				used = (size_t)snprintf(line, sizeof(line), "busy:     ...");
			}
			used += (size_t)snprintf(line + used, sizeof(line) - used, " | %s", one);
		}
		say("%s", line);
		members[best] = 0;
	}
}

static void follow_touches(void);
static bool follow_tiles(void);
static void tell_tiles(void);
static void follow_words(void);
static void tell_scrolling(int percent);

static void *
look(void *arg)
{
	double before = main_cpu();
	int busy = 0, seconds = 0, quiet = 0;

	(void)arg;
	pthread_setname_np("hakios-busy");
	say("busy: %s[%d] watched", me, getpid());
	usleep(700000);
	dispatch_async(dispatch_get_main_queue(), ^{ follow_touches(); });
	for (int told = 0;;) {
		static bool tiles;
		double now;
		int percent;

		usleep(1000000);
		tiles = tiles || follow_tiles();
		now = main_cpu();
		percent = (int)((now - before) * 100);
		before = now;
		busy = percent >= BUSY_PERCENT ? busy + 1 : 0;
		if (++seconds % 5 == 0) {
			tell_scrolling(percent);
			tell_tiles();
			follow_words();
		}
		if (busy < BUSY_SECONDS || told >= REPORTS || quiet-- > 0) {
			continue;
		}
		for (int s = 0; s < SAMPLES; s++) {
			depths[s] = walk(samples[s]);
			usleep(SAMPLE_US);
		}
		tell(percent);
		told++;
		busy = 0;
		quiet = 15;
		before = main_cpu();
	}
	return NULL;
}

/* ---- does it scroll? ---- */

static atomic_uint events, began, moved_page, pans_began, pans_changed, pans_failed;
static char page_class[64];

/* each scroll view under VIEW: does it take a touch at the finger's place, and could it move at all? */
static void
tell_pages(id view, id touch, id event, int depth, int *told)
{
	Class page = objc_getClass("UIScrollView");

	if (view == nil || depth > 40 || *told >= 8) {
		return;
	}
	if ([view isKindOfClass:page]) {
		CGPoint at = ((CGPoint (*)(id, SEL, id))objc_msgSend)(touch, sel_getUid("locationInView:"), view);
		CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(view, sel_getUid("bounds"));
		CGSize content = ((CGSize (*)(id, SEL))objc_msgSend)(view, sel_getUid("contentSize"));
		id pan = ((id (*)(id, SEL))objc_msgSend)(view, sel_getUid("panGestureRecognizer"));
		id hit = ((id (*)(id, SEL, CGPoint, id))objc_msgSend)(view, sel_getUid("hitTest:withEvent:"), at, event);

		(*told)++;
		say("busy:   page %.50s %p %.0fx%.0f of %.0fx%.0f at %.0f,%.0f, finger %.0f,%.0f: scrolls %d, touches %d, hidden %d, alpha %.2f, pan %d state %ld in its %lu, takes it: %.50s",
		    object_getClassName(view), (__bridge void *)view, bounds.size.width, bounds.size.height, content.width, content.height, bounds.origin.x, bounds.origin.y,
		    at.x, at.y, ((BOOL (*)(id, SEL))objc_msgSend)(view, sel_getUid("isScrollEnabled")),
		    ((BOOL (*)(id, SEL))objc_msgSend)(view, sel_getUid("isUserInteractionEnabled")), ((BOOL (*)(id, SEL))objc_msgSend)(view, sel_getUid("isHidden")),
		    ((CGFloat (*)(id, SEL))objc_msgSend)(view, sel_getUid("alpha")), ((BOOL (*)(id, SEL))objc_msgSend)(pan, sel_getUid("isEnabled")),
		    ((long (*)(id, SEL))objc_msgSend)(pan, sel_getUid("state")),
		    (unsigned long)[((id (*)(id, SEL))objc_msgSend)(touch, sel_getUid("gestureRecognizers")) containsObject:pan], hit ? object_getClassName(hit) : "NO");
	}
	for (id below in ((id (*)(id, SEL))objc_msgSend)(view, sel_getUid("subviews"))) {
		tell_pages(below, touch, event, depth + 1, told);
	}
}

/* the gestures the finger is given to, and how far each is */
static void
tell_gestures(id touch, const char *when)
{
	char line[700];
	int n = 0;

	for (id one in ((id (*)(id, SEL))objc_msgSend)(touch, sel_getUid("gestureRecognizers"))) {
		id view = ((id (*)(id, SEL))objc_msgSend)(one, sel_getUid("view"));

		if (n < (int)sizeof(line) - 110) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, ", %.45s:%ld on %.35s", object_getClassName(one), ((long (*)(id, SEL))objc_msgSend)(one, sel_getUid("state")),
			    view ? object_getClassName(view) : "none");
		}
	}
	say("busy:   %s: gestures%s", when, n ? line : " NONE");
}

static void
follow_touches(void)
{
	Class application = objc_getClass("UIApplication"), page = objc_getClass("UIScrollView"), pan = objc_getClass("UIScrollViewPanGestureRecognizer");
	SEL send = sel_getUid("sendEvent:"), offset = sel_getUid("setContentOffset:"), state = sel_getUid("setState:");
	Method m;

	if (application != Nil && (m = class_getInstanceMethod(application, send)) != NULL) {
		void (*before)(id, SEL, id) = (void (*)(id, SEL, id))method_getImplementation(m);

		method_setImplementation(m, imp_implementationWithBlock(^(id self, id event) {
			atomic_fetch_add(&events, 1);
			for (id touch in ((id (*)(id, SEL))objc_msgSend)(event, sel_getUid("allTouches"))) {
				long phase = ((long (*)(id, SEL))objc_msgSend)(touch, sel_getUid("phase"));
				static unsigned ups, moves;

				if (phase == 1) {
					/* (well into a drag: a page that will move has begun by now) */
					if (++moves == 6 && ups < 40) {
						tell_gestures(touch, "dragged");
					}
				} else if (phase == 0) {
					moves = 0;
				} else if (phase == 3 || phase == 4) {
					ups++;
				}
				if (((long (*)(id, SEL))objc_msgSend)(touch, sel_getUid("phase")) == 0) {
					id view = ((id (*)(id, SEL))objc_msgSend)(touch, sel_getUid("view"));

					if (atomic_fetch_add(&began, 1) < 40) {
						char chain[400];
						int n = 0;

						for (int up = 0; view != nil && up < 7 && n < (int)sizeof(chain) - 60; up++) {
							n += snprintf(chain + n, sizeof(chain) - (size_t)n, " < %.45s", object_getClassName(view));
							view = ((id (*)(id, SEL))objc_msgSend)(view, sel_getUid("superview"));
						}
						say("busy: a finger on%s", n ? chain : " nothing");
						if (n) {
							int told = 0;

							tell_pages(((id (*)(id, SEL))objc_msgSend)(touch, sel_getUid("window")), touch, event, 0, &told);
						}
					}
				}
			}
			before(self, send, event);
		}));
	}
	if (page != Nil && (m = class_getInstanceMethod(page, offset)) != NULL) {
		void (*before)(id, SEL, CGPoint) = (void (*)(id, SEL, CGPoint))method_getImplementation(m);

		method_setImplementation(m, imp_implementationWithBlock(^(id self, CGPoint to) {
			if (atomic_fetch_add(&moved_page, 1) % 32 == 0) {
				strlcpy(page_class, object_getClassName(self), sizeof(page_class));
			}
			before(self, offset, to);
		}));
	}
	/* (the method may be the superclass's: then one of its own is added, which calls that) */
	if (pan != Nil && (m = class_getInstanceMethod(pan, state)) != NULL) {
		void (*before)(id, SEL, long) = (void (*)(id, SEL, long))method_getImplementation(m);
		IMP ours = imp_implementationWithBlock(^(id self, long to) {
			atomic_fetch_add(to == 1 ? &pans_began : to == 2 ? &pans_changed : &pans_failed, to == 1 || to == 2 || to >= 4 ? 1 : 0);
			before(self, state, to);
		});

		if (!class_addMethod(pan, state, ours, method_getTypeEncoding(m))) {
			method_setImplementation(m, ours);
		}
	}
	say("busy: %s[%d] touches%s, pages%s and their gestures%s followed", me, getpid(), application ? "" : " NOT", page ? "" : " NOT", pan ? "" : " NOT");
}

/* ---- the weather map's overlay ---- */

struct tile { long x, y, z; double scale; };

static atomic_uint tiles_told;

#define TILE_LINES      260

/* METHOD of CLASS replaced by what MAKE gives for the one before; false (and told) when it is not there or not of TYPES */
static bool
follow_one(Class class, const char *name, const char *types, id (^make)(IMP before, SEL name))
{
	SEL sel = sel_registerName(name);
	Method m = class_getInstanceMethod(class, sel);

	if (m == NULL || strcmp(method_getTypeEncoding(m), types) != 0) {
		say("busy: tile: %s is not as expected: %s", name, m ? method_getTypeEncoding(m) : "missing");
		return false;
	}
	method_setImplementation(m, imp_implementationWithBlock(make(method_getImplementation(m), sel)));
	return true;
}

/* the stations of the tiles' road, counted (tell_tiles() says what each is), and the tiles asked for that have had no answer */
static atomic_uint asked_for, loaded, cancelled, taken, failed, handed, built, could, could_not, runs, seen, may_draw, may_not, drawn;
static struct { struct tile t; long since; bool waits; } waiting[128];
static os_unfair_lock waiting_lock = OS_UNFAIR_LOCK_INIT;
static char run_queue[64];

/* T waits now, or no longer: the ms it had waited, -1 when it did not */
static long
tile_waits(struct tile t, bool waits)
{
	long had = -1, now = now_ms();
	int spare = -1;

	os_unfair_lock_lock(&waiting_lock);
	for (int i = 0; i < (int)(sizeof(waiting) / sizeof(waiting[0])); i++) {
		if (!waiting[i].waits) {
			spare = spare < 0 ? i : spare;
		} else if (waiting[i].t.x == t.x && waiting[i].t.y == t.y && waiting[i].t.z == t.z) {
			had = now - waiting[i].since;
			waiting[i].waits = false;
			spare = i;
		}
	}
	if (waits && spare >= 0) {
		waiting[spare].t = t;
		waiting[spare].since = now;
		waiting[spare].waits = true;
	}
	os_unfair_lock_unlock(&waiting_lock);
	return had;
}

/*
 * How far the tiles have come, every 5 s while it changes and three times after. In the road's order:
 *   asked, loaded, cancelled, waiting   WeatherMaps' overlay: asked by MapKit, its answer, given up by MapKit, neither yet
 *   taken, failed                       MapKit's tile requester has the answer (and gives it to GeoServices' tile loader)
 *   handed                              the loader has given the OverlayTile to VectorKit's resource fetcher
 *   built (canDrawKey)                  VectorKit makes map data of it; canDrawKey is asked first, a no there ends it
 *   runs                                the overlay's own work, once a frame, on its queue
 *   seen, may, not, drawn               a frame that has its tiles in view; may each be drawn; drawn
 */
static void
tell_tiles(void)
{
	static unsigned before, told, quiet;
	unsigned sum = atomic_load(&asked_for) + atomic_load(&loaded) + atomic_load(&cancelled) + atomic_load(&taken) + atomic_load(&failed) +
	    atomic_load(&handed) + atomic_load(&built) + atomic_load(&seen) + atomic_load(&may_draw) + atomic_load(&may_not) + atomic_load(&drawn);
	int count = 0, oldest = -1;
	struct tile t = { 0, 0, 0, 0 };
	long age = 0;

	quiet = sum == before ? quiet + 1 : 0;
	before = sum;
	if (atomic_load(&asked_for) == 0 || quiet > 3 || told >= 60) {
		return;
	}
	told++;
	os_unfair_lock_lock(&waiting_lock);
	for (int i = 0; i < (int)(sizeof(waiting) / sizeof(waiting[0])); i++) {
		if (waiting[i].waits) {
			count++;
			if (oldest < 0 || waiting[i].since < waiting[oldest].since) {
				oldest = i;
			}
		}
	}
	if (oldest >= 0) {
		t = waiting[oldest].t;
		age = now_ms() - waiting[oldest].since;
	}
	os_unfair_lock_unlock(&waiting_lock);
	say("busy: tiles at %ld ms: asked %u loaded %u cancelled %u waiting %d (oldest zoom %ld, %ld ms) | taken %u failed %u | handed %u | "
	    "built %u (canDrawKey yes %u no %u) | runs %u on %s | seen %u may %u not %u drawn %u", now_ms(), atomic_load(&asked_for),
	    atomic_load(&loaded), atomic_load(&cancelled), count, t.z, age, atomic_load(&taken), atomic_load(&failed), atomic_load(&handed),
	    atomic_load(&built), atomic_load(&could), atomic_load(&could_not), atomic_load(&runs), run_queue[0] ? run_queue : "no queue",
	    atomic_load(&seen), atomic_load(&may_draw), atomic_load(&may_not), atomic_load(&drawn));
}

/*
 * WeatherMaps may wait before it loads a tile (its shouldRunImplicationTimer): Task.sleep by the ContinuousClock, to dispatch a time
 * with the top bit set. Does a timer by that clock fire here? Beside it one by the ordinary clock.
 */
static void
try_clocks(void)
{
	static atomic_bool fired;

	for (int i = 0; i < 2; i++) {
		long start = now_ms();

		dispatch_after(dispatch_time(i ? 1ULL << 63 : DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (i) {
				atomic_store(&fired, true);
			}
			say("busy: clock: 200 ms by the %s one took %ld ms", i ? "continuous" : "ordinary", now_ms() - start);
		});
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		if (!atomic_load(&fired)) {
			say("busy: clock: 200 ms by the continuous one are NOT over after 4 s");
		}
	});
}

/* variable NAME of SELF: a Swift Bool, or with NUMBER an Int? (-1 for nil: the byte after it says so); -2 when there is none such */
static long
variable(id self, const char *name, bool number)
{
	Ivar v = class_getInstanceVariable(object_getClass(self), name);
	const uint8_t *at;
	long value;

	if (v == NULL) {
		return -2;
	}
	at = (const uint8_t *)(__bridge const void *)self + ivar_getOffset(v);
	if (!number) {
		return *at;
	}
	memcpy(&value, at, sizeof(value));
	return at[sizeof(value)] == 1 ? -1 : value;
}

/* the first tiles asked of each overlay: how it is set up */
static void
tell_overlay(id self)
{
	static _Atomic(const void *) last;
	static atomic_uint told;
	const void *me_too = (__bridge const void *)self;

	if (atomic_exchange(&last, me_too) == me_too || atomic_fetch_add(&told, 1) >= 12) {
		return;
	}
	say("busy: tile: overlay %.50s %p: zoom %ld to %ld, its data to zoom %ld (-1: any), waits first %ld, fetches %ld", object_getClassName(self), me_too,
	    ((long (*)(id, SEL))objc_msgSend)(self, sel_getUid("minimumZ")), ((long (*)(id, SEL))objc_msgSend)(self, sel_getUid("maximumZ")),
	    variable(self, "baseZoom", true), variable(self, "shouldRunImplicationTimer", false), variable(self, "fetchesTiles", false));
}

/* MapKit's, GeoServices' and VectorKit's part of the road. Many of these run often and for other overlays too: counted, few told. */
static void
follow_road(void)
{
	Class requester = objc_getClass("_MKOverlayTileRequester"), data = objc_getClass("GEOTileData"), overlay = objc_getClass("VKOverlay");
	Class ours = objc_getClass("_TtC11WeatherMaps11OverlayTile");
	static id (*provider)(id, SEL);
	Method m = overlay ? class_getInstanceMethod(overlay, sel_getUid("customTileProvider")) : NULL;

	if (requester == Nil || data == Nil || m == NULL || ours == Nil) {
		say("busy: tile: missing: requester %d data %d overlay %d tile %d", requester != Nil, data != Nil, m != NULL, ours != Nil);
		return;
	}
	provider = (id (*)(id, SEL))method_getImplementation(m);
	follow_one(requester, "_operationFinished:", "v24@0:8@16", ^id(IMP before, SEL name) {
		return ^(id self, id operation) {
			atomic_fetch_add(&taken, 1);
			((void (*)(id, SEL, id))before)(self, name, operation);
		};
	});
	follow_one(requester, "_operationFailed:error:", "v32@0:8@16@24", ^id(IMP before, SEL name) {
		return ^(id self, id operation, NSError *error) {
			if (atomic_fetch_add(&failed, 1) < 5) {
				say("busy: tile: failed: %.80s %ld", error.domain.UTF8String ?: "no error", (long)error.code);
			}
			((void (*)(id, SEL, id, id))before)(self, name, operation, error);
		};
	});
	follow_one(data, "decodedRepresentation", "@16@0:8", ^id(IMP before, SEL name) {
		return ^id(id self) {
			id what = ((id (*)(id, SEL))before)(self, name);

			if (what != nil && object_getClass(what) == ours) {
				atomic_fetch_add(&handed, 1);
			}
			return what;
		};
	});
	follow_one(overlay, "estimatedCostForCustomTileData:", "Q24@0:8@16", ^id(IMP before, SEL name) {
		return ^unsigned long long(id self, id tile) {
			unsigned long long cost = ((unsigned long long (*)(id, SEL, id))before)(self, name, tile);

			if (atomic_fetch_add(&built, 1) < 3) {
				say("busy: tile: made into map data (%.50s, %llu bytes) at %ld ms", tile ? object_getClassName(tile) : "nothing", cost, now_ms());
			}
			return cost;
		};
	});
	follow_one(overlay, "canDrawKey:", "B24@0:8r^{?=IIII}16", ^id(IMP before, SEL name) {
		return ^BOOL(id self, const uint32_t *key) {
			BOOL can = ((BOOL (*)(id, SEL, const uint32_t *))before)(self, name, key);

			if (provider(self, sel_getUid("customTileProvider")) != nil) {
				atomic_fetch_add(can ? &could : &could_not, 1);
			}
			return can;
		};
	});
	/*
	 * The first thing the overlay's own work of a frame asks (OverlaysLogic::runBeforeLayout's task, on VectorKit's queue). Others ask
	 * too, so it is known by its caller: that task's place in VectorKit from this method (24A437: 0x1b6f75620, 0x219c long, the method
	 * at 0x1b743bde8). On another build the runs stay 0 and only "seen" speaks.
	 */
	follow_one(overlay, "customTileProvider", "@16@0:8", ^id(IMP before, SEL name) {
		uintptr_t task = ((uintptr_t)ptrauth_strip((void *)before, ptrauth_key_function_pointer)) - (0x1b743bde8 - 0x1b6f75620);

		return ^id(id self) {
			uintptr_t from = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)) & 0x7fffffffffff;
			id what = ((id (*)(id, SEL))before)(self, name);

			if (what != nil && from - task < 0x219c && atomic_fetch_add(&runs, 1) == 0) {
				strlcpy(run_queue, dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL) ?: "", sizeof(run_queue));
			}
			return what;
		};
	});
	follow_one(overlay, "_updateCustomTileProvider", "v16@0:8", ^id(IMP before, SEL name) {
		return ^(id self) {
			static atomic_uint told;
			id now;

			((void (*)(id, SEL))before)(self, name);
			now = provider(self, sel_getUid("customTileProvider"));
			if (now != nil && atomic_fetch_add(&told, 1) < 12) {
				say("busy: tile: VectorKit has the overlay: zoom %u to %u, tiles of %u, textures of %u, %llu pictures a second, data source %u, at %ld ms",
				    ((unsigned (*)(id, SEL))objc_msgSend)(now, sel_getUid("minimumZ")), ((unsigned (*)(id, SEL))objc_msgSend)(now, sel_getUid("maximumZ")),
				    ((unsigned (*)(id, SEL))objc_msgSend)(now, sel_getUid("tileSize")),
				    ((unsigned short (*)(id, SEL))objc_msgSend)(now, sel_getUid("textureDimension")),
				    ((unsigned long long (*)(id, SEL))objc_msgSend)(now, sel_getUid("desiredDisplayRate")),
				    ((unsigned char (*)(id, SEL))objc_msgSend)(self, sel_getUid("dataSourceType")), now_ms());
			}
		};
	});
}

#define SAID_LINES      400
#define OTHER_LINES     400

static int said[2] = { -1, -1 };        /* the pipe standard error is, and */
static int said_before = -1;            /* what it was */

static void *
hear(void *arg)
{
	/* what WeatherMaps' own messages are about (its strings, 24A437) */
	static const char *const words[] = { "verlay", "Metal", "shader", "Metadata", "pipeline", "OverlayTexturePool", "display rate", "decoding failed", "napshot" };
	char line[2048];
	size_t used = 0;
	unsigned told = 0, snaps = 0, oftens = 0, others = 0;
	ssize_t n;

	(void)arg;
	pthread_setname_np("hakios-busy-says");
	while ((n = read(said[0], line + used, sizeof(line) - 1 - used)) > 0) {
		char *start = line, *end;

		used += (size_t)n;
		line[used] = '\0';
		while ((end = strchr(start, '\n')) != NULL || (start == line && used == sizeof(line) - 1)) {
			size_t length = end ? (size_t)(end - start) : used;
			bool map = false;

			if (end) {
				*end = '\0';
			}
			for (size_t w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
				map |= strstr(start, words[w]) != NULL;
			}
			/* the snapshots' lines have a count of their own; the plug-in's and VFX's, one for every frame, are few */
			bool snap = strstr(start, "napshot") != NULL;
			bool often = strstr(start, "HakiosMetal") != NULL || strstr(start, "Missing reflection") != NULL;
			unsigned *count = snap ? &snaps : often ? &oftens : &told;

			if (map && *count < (often && !snap ? 40u : SAID_LINES)) {
				(*count)++;
				say("busy: says %.700s", start);
			} else if (!map && others++ < OTHER_LINES) {
				(void)write(said_before, start, length);
				(void)write(said_before, "\n", 1);
			}
			start += length + (end ? 1 : 0);
			if (!end) {
				break;
			}
		}
		used -= (size_t)(start - line);
		memmove(line, start, used);
	}
	return NULL;
}

/*
 * With OS_ACTIVITY_DT_MODE the process's os_log goes to standard error, and of that the Metal plug-in keeps the first 200 lines for the
 * console: gone before the map opens. So the map's lines are taken out here, and the others go on to where they went. (Once the plug-in
 * has put its own pipe there, at the first Metal device, ours goes back in its place within 5 s. The other lines keep going to where the
 * first one went, never to the later one: the plug-in may print into ours, and that would be a circle.)
 */
static void
follow_words(void)
{
	static bool tried, heard;
	pthread_t thread;

	if (getenv("OS_ACTIVITY_DT_MODE") == NULL) {
		return;
	}
	if (!tried) {
		tried = true;
		if (pipe(said) != 0) {
			return;
		}
		(void)fcntl(said[1], F_SETFL, O_NONBLOCK);      /* (nobody may ever wait for us) */
		said_before = dup(STDERR_FILENO);
		heard = said_before >= 0 && pthread_create(&thread, NULL, hear, NULL) == 0;
		if (heard) {
			pthread_detach(thread);
		}
	}
	if (heard) {
		(void)dup2(said[1], STDERR_FILENO);
	}
}

static bool
follow_tiles(void)
{
	Class overlay = objc_getClass("_TtC11WeatherMaps24MapKitDynamicTileOverlay"), drawer = objc_getClass("_TtC11WeatherMaps32MapKitDynamicTileOverlayRenderer");

	if (overlay == Nil || drawer == Nil) {
		return false;
	}
	follow_one(overlay, "loadTileAtPath:result:", "v56@0:8{?=qqqd}16@?48", ^id(IMP before, SEL name) {
		return ^(id self, struct tile t, void (^result)(id, id)) {
			void (^ours)(id, id) = ^(id tile, id error) {
				long took = tile_waits(t, false);

				atomic_fetch_add(&loaded, 1);
				if (atomic_fetch_add(&tiles_told, 1) < TILE_LINES) {
					say("busy: tile %ld/%ld/%ld loaded at %ld ms, after %ld: %.60s, error %.200s", t.z, t.x, t.y, now_ms(), took,
					    tile ? object_getClassName(tile) : "NOTHING", error ? [[error description] UTF8String] : "none");
				}
				result(tile, error);
			};

			if (atomic_fetch_add(&asked_for, 1) == 0) {
				try_clocks();
			}
			tell_overlay(self);
			(void)tile_waits(t, true);
			if (atomic_fetch_add(&tiles_told, 1) < TILE_LINES) {
				say("busy: tile %ld/%ld/%ld x%.0f asked for at %ld ms", t.z, t.x, t.y, t.scale, now_ms());
			}
			((void (*)(id, SEL, struct tile, id))before)(self, name, t, result ? ours : nil);
		};
	});
	follow_one(overlay, "cancelLoadingTileAtPath:", "v48@0:8{?=qqqd}16", ^id(IMP before, SEL name) {
		return ^(id self, struct tile t) {
			long waited = tile_waits(t, false);

			atomic_fetch_add(&cancelled, 1);
			if (atomic_fetch_add(&tiles_told, 1) < TILE_LINES) {
				say("busy: tile %ld/%ld/%ld cancelled at %ld ms, after %ld (-1: was answered)", t.z, t.x, t.y, now_ms(), waited);
			}
			((void (*)(id, SEL, struct tile))before)(self, name, t);
		};
	});
	follow_one(drawer, "canDrawKey:withTile:", "B56@0:8{?=qqqd}16@48", ^id(IMP before, SEL name) {
		return ^BOOL(id self, struct tile t, id tile) {
			BOOL may = ((BOOL (*)(id, SEL, struct tile, id))before)(self, name, t, tile);

			atomic_fetch_add(may ? &may_draw : &may_not, 1);
			if (atomic_fetch_add(&tiles_told, 1) < TILE_LINES) {
				say("busy: tile %ld/%ld/%ld with %.50s: %s be drawn", t.z, t.x, t.y, tile ? object_getClassName(tile) : "nothing", may ? "may" : "may NOT");
			}
			return may;
		};
	});
	follow_one(drawer, "useMetalTexture", "B16@0:8", ^id(IMP before, SEL name) {
		return ^BOOL(id self) {
			BOOL metal = ((BOOL (*)(id, SEL))before)(self, name);
			static atomic_uint told;

			if (atomic_fetch_add(&told, 1) < 3) {
				say("busy: tile: drawn into %s", metal ? "a Metal texture" : "an IOSurface");
			}
			return metal;
		};
	});
	follow_one(drawer, "onVisibleTiles:count:", "v32@0:8r^{?=qqqd}16q24", ^id(IMP before, SEL name) {
		return ^(id self, const struct tile *t, long count) {
			static atomic_uint told;

			atomic_fetch_add(&seen, count > 0 ? 1 : 0);
			if (atomic_fetch_add(&told, 1) < 30) {
				say("busy: tile: %ld to be seen, the first %ld/%ld/%ld", count, count > 0 ? t->z : -1, count > 0 ? t->x : -1, count > 0 ? t->y : -1);
			}
			((void (*)(id, SEL, const struct tile *, long))before)(self, name, t, count);
		};
	});
	follow_one(drawer, "drawTileAtPath:withTile:inTexture:withTimestamp:withTileScale:", "v76@0:8{?=qqqd}16@48@56d64f72", ^id(IMP before, SEL name) {
		return ^(id self, struct tile t, id tile, id texture, double at, float scale) {
			atomic_fetch_add(&drawn, 1);
			if (atomic_fetch_add(&tiles_told, 1) < TILE_LINES) {
				say("busy: tile %ld/%ld/%ld drawn into %.40s %lux%lu format %lu usage %lu, time %.2f scale %.2f", t.z, t.x, t.y,
				    texture ? object_getClassName(texture) : "NO texture", texture ? (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_getUid("width")) : 0,
				    texture ? (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_getUid("height")) : 0,
				    texture ? (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_getUid("pixelFormat")) : 0,
				    texture ? (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_getUid("usage")) : 0, at, scale);
			}
			((void (*)(id, SEL, struct tile, id, id, double, float))before)(self, name, t, tile, texture, at, scale);
		};
	});
	follow_one(drawer, "drawTileAtPath:withTile:inIOSurface:withTimestamp:withTileScale:", "v76@0:8{?=qqqd}16@48^{__IOSurface=}56d64f72", ^id(IMP before, SEL name) {
		return ^(id self, struct tile t, id tile, void *surface, double at, float scale) {
			atomic_fetch_add(&drawn, 1);
			if (atomic_fetch_add(&tiles_told, 1) < TILE_LINES) {
				say("busy: tile %ld/%ld/%ld drawn into surface %p, time %.2f scale %.2f", t.z, t.x, t.y, surface, at, scale);
			}
			((void (*)(id, SEL, struct tile, id, void *, double, float))before)(self, name, t, tile, surface, at, scale);
		};
	});
	follow_road();
	follow_words();
	say("busy: the weather map's tiles are followed");
	return true;
}

/* the threads that work most, "NAME P %, ..." */
static void
threads_text(char *text, size_t size)
{
	thread_act_array_t threads;
	mach_msg_type_number_t count;
	size_t at = 0;
	int shown[5], told = 0;

	text[0] = '\0';
	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
		return;
	}
	while (told < 5) {
		int best = -1, most = TH_USAGE_SCALE / 20;      /* (5 % at least) */
		char name[64] = "";
		pthread_t pt;

		for (mach_msg_type_number_t i = 0; i < count; i++) {
			struct thread_basic_info info;
			mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
			bool had = false;

			for (int k = 0; k < told; k++) {
				had |= shown[k] == (int)i;
			}
			if (!had && thread_info(threads[i], THREAD_BASIC_INFO, (thread_info_t)&info, &c) == KERN_SUCCESS && info.cpu_usage > most) {
				most = info.cpu_usage;
				best = (int)i;
			}
		}
		if (best < 0) {
			break;
		}
		shown[told++] = best;
		if ((pt = pthread_from_mach_thread_np(threads[best])) != NULL) {
			pthread_getname_np(pt, name, sizeof(name));
		}
		at += (size_t)snprintf(text + at, size - at, "%s%.40s %d %%", at ? ", " : "", threads[best] == main_thread ? "main" : name[0] ? name : "unnamed",
		    most * 100 / TH_USAGE_SCALE);
		if (at >= size) {
			break;
		}
	}
	for (mach_msg_type_number_t i = 0; i < count; i++) {
		mach_port_deallocate(mach_task_self(), threads[i]);
	}
	vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(threads[0]));
}

static void
tell_scrolling(int percent)
{
	static unsigned was_events, was_pages, was_began;
	unsigned e = atomic_load(&events), p = atomic_load(&moved_page), b = atomic_load(&began);
	char text[260];

	if (e == was_events && p == was_pages) {
		return;
	}
	threads_text(text, sizeof(text));
	say("busy: 5 s: main %d %%, touches %u events %u, scrolled %u times (%s), gestures %u/%u/%u in all; threads %s", percent, b - was_began,
	    e - was_events, p - was_pages, page_class, atomic_load(&pans_began), atomic_load(&pans_changed), atomic_load(&pans_failed), text);
	was_events = e;
	was_pages = p;
	was_began = b;
}

static void
follow_tasks(void)
{
	static atomic_int asked;
	SEL resume = @selector(resume);
	unsigned int count = 0;
	Class *all = objc_copyClassList(&count);

	for (unsigned int i = 0; i < count; i++) {
		unsigned int methods = 0;
		Method *own;
		Class c = all[i];

		while (c != Nil && c != [NSURLSessionTask class]) {
			c = class_getSuperclass(c);
		}
		if (c == Nil) {
			continue;
		}
		own = class_copyMethodList(all[i], &methods);
		for (unsigned int m = 0; m < methods; m++) {
			if (method_getName(own[m]) != resume) {
				continue;
			}
			void (*before)(id, SEL) = (void (*)(id, SEL))method_getImplementation(own[m]);
			static char seen;

			method_setImplementation(own[m], imp_implementationWithBlock(^(NSURLSessionTask *task) {
				int n;

				/* (one class's resume may call its superclass's; a task may be resumed again) */
				if (objc_getAssociatedObject(task, &seen) == nil && (n = atomic_fetch_add(&asked, 1) + 1) <= 200) {
					NSURL *url = task.originalRequest.URL;

					objc_setAssociatedObject(task, &seen, @YES, OBJC_ASSOCIATION_RETAIN);
					say("busy: asks %d (%ld ms) %.60s%.180s", n, now_ms(), url.host.UTF8String ?: "?", url.path.UTF8String ?: "");
					dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
						NSURLResponse *r = task.response;
						NSInteger status = [r isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)r).statusCode : -1;

						say("busy: asked %d: state %ld status %ld bytes %lld (%.60s) error %.60s %ld", n, (long)task.state, (long)status,
						    (long long)task.countOfBytesReceived, r.MIMEType.UTF8String ?: "", task.error.domain.UTF8String ?: "none", (long)task.error.code);
					});
				}
				before(task, resume);
			}));
		}
		free(own);
	}
	free(all);
}

__attribute__((constructor)) static void
busy_start(void)
{
	char args[2048];
	size_t size = sizeof(args) - 1, length;
	const char *at;
	pthread_attr_t attributes;
	pthread_t thread;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return;
	}
	args[size < sizeof(args) ? size : sizeof(args) - 1] = '\0';
	if ((at = strstr(args, "busy=")) == NULL || (at != args && at[-1] != ' ')) {
		return;
	}
	at += sizeof("busy=") - 1;
	length = strcspn(at, " ");
	if (proc_name(getpid(), me, sizeof(me)) <= 0 || strlen(me) != length || strncmp(me, at, length) != 0) {
		return;
	}
	(void)now_ms();
	main_thread = mach_thread_self();       /* (constructors run on the main thread) */
	stack_high = (uint64_t)pthread_get_stackaddr_np(pthread_self());
	stack_low = stack_high - pthread_get_stacksize_np(pthread_self());
	pthread_attr_init(&attributes);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	follow_tasks();
	(void)pthread_create(&thread, &attributes, look, NULL);
	pthread_attr_destroy(&attributes);
}
