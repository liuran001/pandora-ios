/*
 * The pictures that move by themselves, slower while nobody touches the screen. (pandora, 2026-12-24, heat; a part of HakiosMetalCA.m)
 *
 * With an Astronomy wallpaper on the lock screen the phone drew 60 frames a second for as long as the screen was on: 0.9 s of CPU a
 * second (backboardd 0.63, the wallpaper 0.10, the kernel 0.14) and a third of the GPU's time; with a still one it is 0.11 s (run main1:
 * about 300 mA more from the battery). Every frame of the wallpaper is a frame of the whole screen for the window server.
 *
 * So in the wallpapers' processes and in Weather: 3 s after the last finger or button (sysctl kern.hakios.untouched, input.c) every
 * CADisplayLink gets 20 frames a second at most (Weather's 30), and what it had asked for again with the next frame after a touch. The
 * clock looked at is that of the frames themselves (-nextDrawable), so nothing wakes up for this while nothing is drawn.
 *
 * Boot-arg anim_ease=0: as before. Said: "anim: ...".
 */
#ifndef HAKIOS_ANIM_EASE_H
#define HAKIOS_ANIM_EASE_H

#define ANIM_POSTER_FPS         20
#define ANIM_WEATHER_FPS        30

struct anim_range {                             /* CAFrameRateRange */
	float least, most, wanted;
};

static float anim_fps;                          /* 0: not in this process */
static os_unfair_lock anim_lock = OS_UNFAIR_LOCK_INIT;
static NSHashTable *anim_links;                 /* weak */
static _Atomic bool anim_eased, anim_new;
static IMP anim_orig_add, anim_orig_pause, anim_orig_range, anim_orig_fps;
static char anim_key;                           /* on a link that is slowed down: what it had asked for */

static void
anim_note(id link)
{
	os_unfair_lock_lock(&anim_lock);
	if (![anim_links containsObject:link]) {
		[anim_links addObject:link];
		atomic_store(&anim_new, true);
	}
	os_unfair_lock_unlock(&anim_lock);
}

static void
anim_slow(id link)
{
	struct anim_range had;

	if (objc_getAssociatedObject(link, &anim_key) != nil) return;
	had = ((struct anim_range (*)(id, SEL))objc_msgSend)(link, @selector(preferredFrameRateRange));
	if (had.wanted > 0 && had.wanted <= anim_fps) return;
	objc_setAssociatedObject(link, &anim_key, [NSData dataWithBytes:&had length:sizeof(had)], OBJC_ASSOCIATION_RETAIN);
	((void (*)(id, SEL, struct anim_range))anim_orig_range)(link, @selector(setPreferredFrameRateRange:),
	    (struct anim_range){ 10, anim_fps, anim_fps });
}

static void
anim_as_asked(id link)
{
	NSData *kept = objc_getAssociatedObject(link, &anim_key);
	struct anim_range had;

	if (kept == nil) return;
	[kept getBytes:&had length:sizeof(had)];
	objc_setAssociatedObject(link, &anim_key, nil, OBJC_ASSOCIATION_RETAIN);
	/* (-setPreferredFramesPerSecond: N is kept as N, N, N, 0 the default; a range that is not a valid one throws) */
	if (had.least == had.most && had.most == had.wanted) {
		((void (*)(id, SEL, NSInteger))anim_orig_fps)(link, @selector(setPreferredFramesPerSecond:), (NSInteger)had.wanted);
	} else {
		((void (*)(id, SEL, struct anim_range))anim_orig_range)(link, @selector(setPreferredFrameRateRange:), had);
	}
}

/* (on the main thread, whose run loop these links are on) */
static void
anim_apply(void)
{
	static unsigned times;
	const bool eased = atomic_load(&anim_eased);
	NSArray *links;

	os_unfair_lock_lock(&anim_lock);
	links = anim_links.allObjects;
	os_unfair_lock_unlock(&anim_lock);
	for (id link in links) {
		eased ? anim_slow(link) : anim_as_asked(link);
	}
	if (++times <= 10 || times % 64 == 0) {
		hm_print("anim: %lu display links %s (%u times)\n", (unsigned long)links.count, eased ? "slowed down: untouched" : "as they asked",
		    times);
	}
}

/* with every frame drawn */
static void
anim_frame(void)
{
	static _Atomic bool failed;
	int untouched = 0;
	size_t size = sizeof(untouched);
	bool eased, added;

	if (anim_fps == 0 || atomic_load(&failed)) return;
	if (sysctlbyname("kern.hakios.untouched", &untouched, &size, NULL, 0) != 0) {
		atomic_store(&failed, true);
		hm_print("anim: the kernel does not say whether the screen is touched (%s): nothing slowed down\n", strerror(errno));
		return;
	}
	eased = untouched != 0;
	added = atomic_exchange(&anim_new, false);
	if (atomic_exchange(&anim_eased, eased) != eased || (added && eased)) {
		dispatch_async(dispatch_get_main_queue(), ^{ anim_apply(); });
	}
}

static void
anim_add(id self, SEL cmd, id loop, id mode)
{
	anim_note(self);
	((void (*)(id, SEL, id, id))anim_orig_add)(self, cmd, loop, mode);
}

/* (a link that was there before us is known from here on) */
static void
anim_pause(id self, SEL cmd, BOOL paused)
{
	anim_note(self);
	((void (*)(id, SEL, BOOL))anim_orig_pause)(self, cmd, paused);
}

/* the program asks for another rate: that is what it gets back; slowed down again if it was */
static void
anim_range(id self, SEL cmd, struct anim_range range)
{
	objc_setAssociatedObject(self, &anim_key, nil, OBJC_ASSOCIATION_RETAIN);
	((void (*)(id, SEL, struct anim_range))anim_orig_range)(self, cmd, range);
	if (atomic_load(&anim_eased)) anim_slow(self);
}

static void
anim_set_fps(id self, SEL cmd, NSInteger fps)
{
	objc_setAssociatedObject(self, &anim_key, nil, OBJC_ASSOCIATION_RETAIN);
	((void (*)(id, SEL, NSInteger))anim_orig_fps)(self, cmd, fps);
	if (atomic_load(&anim_eased)) anim_slow(self);
}

static void
anim_install(void)
{
	Class link = objc_getClass("CADisplayLink");
	const char *name = getprogname();
	Method add, pause, range, fps;
	float most = 0;

	if (name != NULL && hm_listed(HM_POSTERS, name)) most = ANIM_POSTER_FPS;
	if (name != NULL && strcmp(name, "Weather") == 0) most = ANIM_WEATHER_FPS;
	if (most == 0 || anim_fps != 0 || link == Nil || hm_boot_arg_set("anim_ease=0")) return;
	add = class_getInstanceMethod(link, @selector(addToRunLoop:forMode:));
	pause = class_getInstanceMethod(link, @selector(setPaused:));
	range = class_getInstanceMethod(link, @selector(setPreferredFrameRateRange:));
	fps = class_getInstanceMethod(link, @selector(setPreferredFramesPerSecond:));
	if (add == NULL || pause == NULL || range == NULL || fps == NULL ||
	    class_getInstanceMethod(link, @selector(preferredFrameRateRange)) == NULL) {
		hm_print("anim: CADisplayLink is not as known: nothing slowed down\n");
		return;
	}
	/* (kept: this file is built without ARC, and the table given back to the pool took every wallpaper and Weather down in
	 * -containsObject:, run r1226-all) */
	anim_links = [[NSHashTable weakObjectsHashTable] retain];
	/* (the setters first: the others' use them) */
	anim_orig_range = method_setImplementation(range, (IMP)anim_range);
	anim_orig_fps = method_setImplementation(fps, (IMP)anim_set_fps);
	anim_orig_pause = method_setImplementation(pause, (IMP)anim_pause);
	anim_orig_add = method_setImplementation(add, (IMP)anim_add);
	anim_fps = most;
	hm_print("anim: %.0f frames a second at most once nobody has touched the screen for 3 s (anim_ease=0: not)\n", (double)most);
}

#endif /* HAKIOS_ANIM_EASE_H */
