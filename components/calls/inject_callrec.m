/*
 * libhakios-callrec.dylib: a call's two sides for iOS's own call recording, in avconferenced (etc/inject.conf). 2026-12-22,
 * iOS 27 (24A437). Does nothing without the boot-arg voice_rec=3 (drivers/board/voice_rec.h).
 *
 * The Phone app's record button ends in avconferenced: its VCSystemAudioCapture taps the "process" -3 for the call's uplink and
 * -2 for its downlink (-startAudioQueue: AudioToolbox's ATAudioTap on an AudioQueue). On an iPhone those are streams of the
 * baseband's audio device; here a call's sound stays in the audio DSP and there is no such stream. The same class can also
 * take its sound from a device object of its own (-startAudioHALPlugInSource:: it makes one with -initWithConfig:, which is
 * told the format, a function and its context, and starts it). So a tap of -3 or -2 is sent that way, and the device object it
 * gets is ours: it hands over what the kernel's /dev/hakios-callrec gives. Everything after that is Apple's, unchanged, and every
 * other tap is left alone.
 *
 * Whether the notice that the call is recorded goes to the other side is inject_calls.m's part; the kernel ends the samples here
 * when it does not.
 *
 * Lines on /dev/console: "hakios-callrec: ...".
 */
#import <Foundation/Foundation.h>
#import <CoreAudioTypes/CoreAudioTypes.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "callrec_pcm.h"

#define TAP_UPLINK      (-3)
#define TAP_DOWNLINK    (-2)
#define SOURCE_PLUGIN   2               /* -startAudioHALPlugInSource:'s: a VCAudioHALPluginDevice */

static void
say(const char *format, ...)
{
	static int said;
	char line[600];
	int n = snprintf(line, sizeof(line), "hakios-callrec: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 1000) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* ---- what -[VCAudioHALPluginDevice initWithConfig:] is given (its type encoding is checked before anything is hooked) ------------- */

struct plugin_buffer {
	void *data;
	uint32_t bytes, zero;
};
typedef void (*plugin_sink)(void *context, struct plugin_buffer *buffer, const AudioTimeStamp *at, uint32_t frames);

struct plugin_config {
	AudioStreamBasicDescription format;
	uint32_t frames, zero;                  /* a call's of the function */
	void *context;
	plugin_sink sink;
	void *remote;
};
_Static_assert(sizeof(AudioStreamBasicDescription) == 0x28 && offsetof(struct plugin_config, context) == 0x30 &&
    offsetof(struct plugin_config, sink) == 0x38, "the configuration's layout");
#define CONFIG_BEGINS   "@24@0:8^{tagVCAudioHALPluginConfiguration={tagVCAudioFrameFormat={AudioStreamBasicDescription=dIIIIIIII}I}"

struct tap_settings {                           /* VCSystemAudioCapture's _tapSettings, as its encoding says */
	uint32_t type;
	int32_t pid;
};
#define SETTINGS_BEGIN  "{tagVCSystemAudioCaptureTapSettings=\"tapType\"I\"\"(?=\"audioProcessIdToTap\"i"

/* ---- the feeders: one for each side, one reader of the device for both ------------------------------------------------------------ */

@interface HKCallFeeder : NSObject {
@public
	struct plugin_config config;
	struct callrec_pcm pcm;
	unsigned side;                          /* 0 the uplink, 1 the downlink: the device's channels */
	bool on;                                /* (under the lock) */
	char *out;
	uint32_t have;
	uint64_t frames;
}
@end

static pthread_mutex_t lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;      /* held while a feeder's function runs: after -stop none does */
static NSMutableArray<HKCallFeeder *> *feeders;                 /* those that are on */
static bool reading;

static void
feed(HKCallFeeder *f, int16_t sample)
{
	uint32_t frame = f->pcm.channels * f->pcm.bytes;

	if (!callrec_pcm_put(&f->pcm, sample, f->out + f->have * frame)) {
		return;
	}
	if (++f->have == f->config.frames) {
		struct plugin_buffer buffer = { f->out, f->have * frame, 0 };
		AudioTimeStamp at = { .mSampleTime = (double)f->frames, .mHostTime = mach_absolute_time(),
			              .mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid };

		f->config.sink(f->config.context, &buffer, &at, f->have);
		if (f->frames == 0) {
			say("the %s: iOS has its first %u frames", f->side ? "downlink" : "uplink", f->have);
		}
		f->frames += f->have;
		f->have = 0;
	}
}

/* its own thread, while a feeder is on */
static void *
reader(void *device)
{
	static int16_t got[2 * 1920];
	int fd = (int)(intptr_t)device;
	uint64_t frames = 0;
	int32_t peak[2] = { 0, 0 };

	pthread_setname_np("hakios.callrec");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	for (;;) {
		ssize_t n = read(fd, got, sizeof(got));
		int error = errno;

		pthread_mutex_lock(&lock);
		if (n < 0 && error != EINTR && error != EAGAIN) {
			say("the kernel ends the samples (%s): the call is over, or its other side was not told of the recording", strerror(error));
			[feeders removeAllObjects];
		}
		if (feeders.count == 0) {
			reading = false;
			close(fd);              /* (under the lock: the next -start opens it anew) */
			pthread_mutex_unlock(&lock);
			break;
		}
		@autoreleasepool {
			for (HKCallFeeder *f in [feeders copy]) {
				for (ssize_t i = 0; i < n / 4; i++) {
					feed(f, got[2 * i + f->side]);
				}
			}
		}
		pthread_mutex_unlock(&lock);
		for (ssize_t i = 0; i < n / 4 * 2; i++) {
			peak[i & 1] = MAX(peak[i & 1], abs(got[i]));
		}
		frames += n > 0 ? (uint64_t)n / 4 : 0;
		if (n < (ssize_t)sizeof(got)) {
			usleep(5000);
		}
	}
	say("%llu frames read from the call; the peaks: uplink %d, downlink %d of 32768", frames, peak[0], peak[1]);
	return NULL;
}

@implementation HKCallFeeder

- (BOOL)start
{
	bool ok = true;

	pthread_mutex_lock(&lock);
	if (feeders == nil) {
		feeders = [NSMutableArray array];
	}
	if (!reading) {
		int fd = open("/dev/hakios-callrec", O_RDONLY | O_NONBLOCK);
		pthread_t thread;

		if (fd < 0) {
			say("/dev/hakios-callrec does not open: %s (ENXIO: no call, or no way for the notice): iOS is told the capture failed",
			    strerror(errno));
			ok = false;
		} else if (pthread_create(&thread, NULL, reader, (void *)(intptr_t)fd) != 0) {
			close(fd);
			ok = false;
		} else {
			pthread_detach(thread);
			reading = true;
		}
	}
	if (ok && !on) {
		on = true;
		[feeders addObject:self];
	}
	pthread_mutex_unlock(&lock);
	say("the %s's capture %s", side ? "downlink" : "uplink", ok ? "starts" : "DOES NOT START");
	return ok;
}

- (BOOL)stop
{
	bool was;

	pthread_mutex_lock(&lock);
	was = on;
	on = false;
	[feeders removeObjectIdenticalTo:self];
	pthread_mutex_unlock(&lock);
	if (was) {
		say("the %s's capture stops: %llu frames given to iOS", side ? "downlink" : "uplink", frames);
	}
	return YES;
}

- (void)invalidate
{
	[self stop];
}

- (void)configureRemoteDeviceInfo:(id)info
{
}

- (void)dealloc
{
	free(out);
}

@end

/* ---- VCSystemAudioCapture's tap of a call, sent to a feeder ------------------------------------------------------------------------ */

static IMP start_was, stop_was, init_was;
static ptrdiff_t settings_at;
static __thread int wanted;             /* the tap whose device object is being made on this thread; 0 none */
static __thread void *wanted_by;        /* its capture: the function's context in the configuration */
static char ours;                       /* (the capture's mark) */

/* a method of the init family: what is returned is the caller's */
static void *
device_init(void *self, SEL _cmd, const struct plugin_config *config)
{
	const AudioStreamBasicDescription *f = &config->format;
	HKCallFeeder *feeder;

	if (wanted == 0 || config->context != wanted_by) {
		return ((void *(*)(void *, SEL, const struct plugin_config *))init_was)(self, _cmd, config);
	}
	/* (self, allocated and never initialised, is left: a few hundred bytes for each capture) */
	say("iOS wants %g Hz, format %#x flags %#x, %u bits, %u channels, %u frames at a time", f->mSampleRate, (unsigned)f->mFormatID,
	    (unsigned)f->mFormatFlags, (unsigned)f->mBitsPerChannel, (unsigned)f->mChannelsPerFrame, config->frames);
	feeder = [[HKCallFeeder alloc] init];
	feeder->config = *config;
	feeder->side = wanted == TAP_DOWNLINK;
	if (f->mFormatID != kAudioFormatLinearPCM || (f->mFormatFlags & kAudioFormatFlagIsBigEndian) || config->sink == NULL ||
	    config->frames == 0 || config->frames > 48000 ||
	    !callrec_pcm_set(&feeder->pcm, f->mSampleRate, f->mFormatFlags & kAudioFormatFlagIsFloat, f->mBitsPerChannel, f->mChannelsPerFrame,
	    f->mFormatFlags & kAudioFormatFlagIsNonInterleaved) ||
	    (feeder->out = calloc(config->frames, feeder->pcm.channels * feeder->pcm.bytes)) == NULL) {
		say("A FORMAT NOT MADE HERE: no recording");
		return NULL;
	}
	return (__bridge_retained void *)feeder;
}

static BOOL
capture_start(id self, SEL _cmd)
{
	const struct tap_settings *settings = (const void *)((const char *)(__bridge void *)self + settings_at);
	BOOL ok;

	if (settings->pid != TAP_UPLINK && settings->pid != TAP_DOWNLINK) {
		return ((BOOL (*)(id, SEL))start_was)(self, _cmd);
	}
	say("iOS taps the call's %s (tap type %u, process %d)", settings->pid == TAP_UPLINK ? "uplink" : "downlink", settings->type, settings->pid);
	wanted = settings->pid;
	wanted_by = (__bridge void *)self;
	ok = ((BOOL (*)(id, SEL, unsigned))objc_msgSend)(self, sel_registerName("startAudioHALPlugInSource:"), SOURCE_PLUGIN);
	wanted = 0;
	if (ok) {
		objc_setAssociatedObject(self, &ours, @YES, OBJC_ASSOCIATION_RETAIN);
	}
	say("the capture is %s", ok ? "running" : "REFUSED");
	return ok;
}

static BOOL
capture_stop(id self, SEL _cmd)
{
	if (objc_getAssociatedObject(self, &ours) == nil) {
		return ((BOOL (*)(id, SEL))stop_was)(self, _cmd);
	}
	objc_setAssociatedObject(self, &ours, nil, OBJC_ASSOCIATION_RETAIN);
	return ((BOOL (*)(id, SEL, unsigned))objc_msgSend)(self, sel_registerName("stopAudioHALPlugInSource:"), SOURCE_PLUGIN);
}

static Method
method(Class class, const char *name, const char *encoding)
{
	Method m = class ? class_getInstanceMethod(class, sel_registerName(name)) : NULL;
	const char *is = m ? method_getTypeEncoding(m) : NULL;

	if (is == NULL || strncmp(is, encoding, strlen(encoding)) != 0) {
		say("-[%s %s] is %s, not as expected", class ? class_getName(class) : "(no class)", name, is ?: "not there");
		return NULL;
	}
	return m;
}

__attribute__((constructor)) static void
callrec_init(void)
{
	char args[2048] = " ";
	size_t size = sizeof(args) - 2;

	if (strcmp(getprogname(), "avconferenced") != 0 || sysctlbyname("kern.bootargs", args + 1, &size, NULL, 0) != 0 ||
	    strstr(args, " voice_rec=3") == NULL) {
		return;
	}
	Class capture = objc_getClass("VCSystemAudioCapture"), device = objc_getClass("VCAudioHALPluginDevice");
	Ivar settings = capture ? class_getInstanceVariable(capture, "_tapSettings") : NULL;
	Method start = method(capture, "startAudioQueue", "B16@0:8"), stop = method(capture, "stopAudioQueue", "B16@0:8");
	Method init = method(device, "initWithConfig:", CONFIG_BEGINS);

	if (start == NULL || stop == NULL || init == NULL || method(capture, "startAudioHALPlugInSource:", "B20@0:8I16") == NULL ||
	    method(capture, "stopAudioHALPlugInSource:", "B20@0:8I16") == NULL || settings == NULL ||
	    strncmp(ivar_getTypeEncoding(settings), SETTINGS_BEGIN, strlen(SETTINGS_BEGIN)) != 0) {
		say("this AVConference is another one: nothing done, a call's recording stays without sound");
		return;
	}
	settings_at = ivar_getOffset(settings);
	init_was = method_setImplementation(init, (IMP)device_init);
	start_was = method_setImplementation(start, (IMP)capture_start);
	stop_was = method_setImplementation(stop, (IMP)capture_stop);
	say("loaded: iOS's taps of a call are given the kernel's");
}
