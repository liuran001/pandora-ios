/*
 * (boot-arg motion_fusion=1, off by default) CoreMotion's device motion -- attitude, gravity, the user's acceleration, the
 * rates -- for every program, through Apple's own path: a HID service of page 0xff0c, usage 5, that sends the motion
 * processor's 60-byte reports. The report and where it comes from: fusion_report.h.
 *
 * CoreMotion 24A437 inside each program opens that service by itself for the reference frame without a compass (mode 3,
 * CLSensorFusionService6AxisSPU; its first try, the "fast path" of Apple's driver, may fail: it then takes the service's
 * events, 0x1a8415a14 and 0x1a840898c). The frames that follow the north want usage 4 and stay as they are.
 *
 * Nothing runs while nobody asks: the thread sleeps on a condition until a client sets a "ReportInterval" (inject.c,
 * service_set_property() -> service_interval_changed), and sleeps again once it is back at 0.
 *
 * components/sensors/motion.m answers device motion itself inside its five programs, which so never open this service: it
 * is not worked out twice. motion_fusion=2 lets Measure and the games take this service instead (motion.m says how).
 *
 * Included after hid_gyro.h, whose feed, kernel numbers and service declarations it uses.
 */
#ifndef HAKIOS_HID_FUSION_H
#define HAKIOS_HID_FUSION_H

#include "fusion_report.h"

#define HID_PAGE_SPU_MOTION     0xff0c
#define HID_USAGE_FUSION_6AXIS  5

typedef IOHIDEventRef (*fusion_event_fn)(CFAllocatorRef allocator, uint64_t time, uint32_t page, uint32_t usage, uint32_t version,
    const uint8_t *bytes, CFIndex length, uint32_t options);

static pthread_mutex_t fusion_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fusion_asked = PTHREAD_COND_INITIALIZER;

/* from service_set_property(): a client has set a service's interval, maybe this one's */
static void
fusion_interval_changed(void)
{
	pthread_mutex_lock(&fusion_lock);
	pthread_cond_signal(&fusion_asked);
	pthread_mutex_unlock(&fusion_lock);
}

/* The kernel's latest sample, if it carries both sensors. */
static bool
fusion_kernel_sample(uint32_t *number, uint64_t *time, int mg[3], int mrad[3])
{
	char text[128];
	size_t size = sizeof(text) - 1;
	unsigned long long when;

	if (sysctlbyname("hw.sensors.sample", text, &size, NULL, 0) != 0) {
		return false;
	}
	text[size < sizeof(text) ? size : sizeof(text) - 1] = '\0';
	if (sscanf(text, "%u %llu %d %d %d %d %d %d", number, &when, &mg[0], &mg[1], &mg[2], &mrad[0], &mrad[1], &mrad[2]) != 8 ||
	    *number == 0) {
		return false;
	}
	*time = when;
	return true;
}

static void *
fusion_thread(void *client)
{
	static mach_timebase_info_data_t base;
	struct motion_feed feed = { 0 };
	struct fusion state = { 0 };
	struct fusion_report report;
	struct service *kept = NULL;
	IOHIDServiceClientRef service;
	fusion_event_fn create;
	unsigned sent = 0, before = 0;
	int waited = 0;

	pthread_setname_np("hakios fusion");
	mach_timebase_info(&base);
	while (!gyro_for_darwin()) {
		if (++waited > ORIENTATION_WAIT_S) {
			say("hakios: fusion: the kernel gives no accelerometer and gyroscope: no device motion service\n");
			return NULL;
		}
		sleep(1);
	}
	create = (fusion_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateVendorDefinedEvent");
	if (create == NULL) {
		say("hakios: fusion: this Darwin's IOKit has no IOHIDEventCreateVendorDefinedEvent: no device motion service\n");
		return NULL;
	}
	service_interval_changed = fusion_interval_changed;
	{
		/* (what fuxi's services say of themselves beside the usual; the intervals: off until someone asks) */
		CFNumberRef none = number(0);
		const void *keys[] = { CFSTR("Transport"), CFSTR("HIDDefaultBehavior"), CFSTR("ReportInterval"), CFSTR("BatchInterval") };
		const void *values[] = { CFSTR("SPU"), kCFBooleanTrue, none, none };
		CFDictionaryRef more = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		service = make_service_with((IOHIDEventSystemClientRef)client, "HakiOS device motion", HID_PAGE_SPU_MOTION,
		    HID_USAGE_FUSION_6AXIS, false, &kept, more);
		CFRelease(more);
		CFRelease(none);
	}
	say("hakios: fusion: device motion service %p (page %#x, usage %d)\n", (void *)service, HID_PAGE_SPU_MOTION,
	    HID_USAGE_FUSION_6AXIS);
	if (service == NULL) {
		return NULL;
	}
	for (;;) {
		long long asked;
		uint32_t kernel_number;
		uint64_t time, time_us;
		int mg[3], mrad[3];

		pthread_mutex_lock(&fusion_lock);
		if (!fusion_wanted(kept->report_interval)) {
			if (sent != before) {
				say("hakios: fusion: nobody asks any more (%u reports): asleep\n", sent - before);
				before = sent;
			}
			while (!fusion_wanted(kept->report_interval)) {
				pthread_cond_wait(&fusion_asked, &fusion_lock);
			}
			say("hakios: fusion: asked for device motion every %lld us\n", kept->report_interval);
		}
		asked = kept->report_interval;
		pthread_mutex_unlock(&fusion_lock);

		if (fusion_kernel_sample(&kernel_number, &time, mg, mrad) && kernel_number != feed.seen) {
			/* (every sample goes into the attitude, sent or not) */
			time_us = time * base.numer / base.denom / 1000;
			bool ready = fusion_step(&state, mg, mrad, time_us, &report);

			if (motion_feed_take(&feed, kernel_number, time_us, asked) && ready) {
				IOHIDEventRef event = create(NULL, time, HID_PAGE_SPU_MOTION, HID_USAGE_FUSION_6AXIS, 0,
				    (const uint8_t *)&report, sizeof(report), 0);

				if (event != NULL) {
					IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
					IOHIDVirtualServiceClientDispatchEvent(service, event);
					CFRelease(event);
					if (sent++ == 0) {
						say("hakios: fusion: the first report sent: q %.3f %.3f %.3f %.3f\n", report.q[0], report.q[1],
						    report.q[2], report.q[3]);
					}
				}
			}
		}
		usleep(MOTION_LOOK_MS * 1000);
	}
	return NULL;
}

/* From the input thread, beside gyro_start(). */
static void
fusion_start(IOHIDEventSystemClientRef client)
{
	pthread_t thread;
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (strstr(arguments, "motion_fusion=1") == NULL && strstr(arguments, "motion_fusion=2") == NULL)) {
		return;
	}
	if (pthread_create(&thread, NULL, fusion_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
}

#endif /* HAKIOS_HID_FUSION_H */
