/*
 * The Phone app's own call recording, our provider's part of it; in inject_calls.m, in callservicesd. 2026-12-22. All of it only
 * with the boot-arg voice_rec=3 (drivers/board/voice_rec.h: the tap of a call's sound in the audio DSP).
 *
 * The record button is there and enabled when callservicesd's -[CSDCall recordingAvailability] finds no reason against it. What
 * is the provider's: the call's CXCallUpdate must say supportsRecording, and give the tokens AVConference taps the call's audio by
 * (+[AVCBasebandAudioTap registerForTapWithError:], as CommCenter's calls have them). The other reasons (the feature, the region,
 * Lockdown, more calls than one ...) are Apple's to give: they are only logged here.
 *
 * The notice: before and after a recording callservicesd plays "this call is being recorded" with an AVAudioPlayer whose session
 * has a microphone injection mode, for the other side to hear it: Apple mixes it into the microphone. A call's microphone is in the
 * audio DSP here, so the same file is also written to /dev/hakios-callnote, which plays it into the call's uplink. Apple's player
 * runs as ever. A call without that way is not offered as one that can be recorded, and the kernel ends a recording that comes
 * without its notice.
 */
#include <AudioToolbox/ExtendedAudioFile.h>
#include <dlfcn.h>
#include <time.h>

@interface NSObject (HKRecording)
+ (id)registerForTapWithError:(NSError **)error;
+ (BOOL)unregisterFromTapWithError:(NSError **)error;
- (BOOL)didSucceed;
- (long long)tapToken;
- (long long)uplinkToken;
- (long long)downlinkToken;
- (void)setCombinedAudioStreamToken:(long long)token;
- (void)setUplinkStreamToken:(long long)token;
- (void)setDownlinkStreamToken:(long long)token;
- (NSError *)recordingAllowedError;
- (NSError *)recordingDisabledError;
- (id)audioSession;
- (NSURL *)url;
@end

static bool rec_on;                     /* voice_rec=3 */
static bool rec_registered;

static Class
rec_tap_class(void)
{
	if (objc_getClass("AVCBasebandAudioTap") == Nil) {
		dlopen("/System/Library/PrivateFrameworks/AVConference.framework/AVConference", RTLD_LAZY);
	}
	return objc_getClass("AVCBasebandAudioTap");
}

/* the call can be recorded: said to iOS (on our queue) */
static void
rec_offer(NSUUID *uuid, long long both, long long uplink, long long downlink)
{
	id update = [[objc_getClass("CXCallUpdate") alloc] init], tokens = [[objc_getClass("CXCallTokens") alloc] init];

	if (call_by_uuid(uuid) == NULL) {
		return;                 /* (over by now) */
	}
	if (tokens == nil || ![update respondsToSelector:@selector(setSupportsRecording:)] || ![update respondsToSelector:@selector(setCallTokens:)]) {
		say("recording: this CallKit has no call tokens: not offered");
		return;
	}
	[tokens setCombinedAudioStreamToken:both];
	[tokens setUplinkStreamToken:uplink];
	[tokens setDownlinkStreamToken:downlink];
	[update setSupportsRecording:YES];
	[update setCallTokens:tokens];
	[provider reportCallWithUUID:uuid updated:update];
	say("recording: iOS is told that this call can be recorded (tokens %s)", both && uplink && downlink ? "given" : "INCOMPLETE");
}

static void
rec_register(NSUUID *uuid)
{
	/* (it asks avconferenced and waits: not on our queue, which has the calls to follow) */
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		Class tap = rec_tap_class();
		NSError *error = nil;
		id result = [tap respondsToSelector:@selector(registerForTapWithError:)] ? [tap registerForTapWithError:&error] : nil;

		if (result == nil || ![result didSucceed]) {
			say("recording: NO TOKENS for the call's audio (%s): not offered", tap == Nil ? "no AVCBasebandAudioTap" :
			    error ? error.description.UTF8String : "no reason given");
			return;
		}
		long long both = [result tapToken], uplink = [result uplinkToken], downlink = [result downlinkToken];

		dispatch_async(queue, ^{
			rec_registered = true;
			rec_offer(uuid, both, uplink, downlink);
		});
	});
}

/* with each look at the modem (150 ms): a connected call is offered once its uplink takes the notice */
static void
rec_tick(void)
{
	bool any = false;

	if (!rec_on) {
		return;
	}
	for (int i = 0; i < MAX_CALLS; i++) {
		struct hk_call *c = &calls[i];
		int fd;

		any = any || c->used;
		if (!c->used || !c->connected || c->rec_done || c->rec_ticks++ % 4 != 0) {
			continue;
		}
		fd = open("/dev/hakios-callnote", O_WRONLY | O_NONBLOCK);
		if (fd >= 0) {
			close(fd);
			c->rec_done = true;
			say("recording: call %u: the other side can hear the notice; asking for the audio's tokens", c->id);
			rec_register(c->uuid);
		} else if (c->rec_ticks > 100) {
			c->rec_done = true;
			say("recording: call %u is NOT OFFERED: /dev/hakios-callnote does not open in 15 s: %s", c->id, strerror(errno));
		}
	}
	if (!any && rec_registered) {
		rec_registered = false;
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			NSError *error = nil;

			if (![rec_tap_class() unregisterFromTapWithError:&error]) {
				say("recording: the audio's tokens are not given back: %s", error.description.UTF8String);
			}
		});
	}
}

/* ---- the notice, into the uplink ------------------------------------------------------------------------------------- */

static dispatch_queue_t rec_notes;      /* one notice after the other */
static uint32_t rec_note_now;           /* a new notice, or a stop, ends the one that goes */

static void
rec_note_play(NSURL *url, uint32_t mine)
{
	static OSStatus (*file_open)(CFURLRef, ExtAudioFileRef *), (*file_dispose)(ExtAudioFileRef);
	static OSStatus (*file_set)(ExtAudioFileRef, ExtAudioFilePropertyID, UInt32, const void *);
	static OSStatus (*file_read)(ExtAudioFileRef, UInt32 *, AudioBufferList *);
	const AudioStreamBasicDescription format = {
		.mSampleRate = 48000, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = 2, .mFramesPerPacket = 1, .mBytesPerFrame = 2, .mChannelsPerFrame = 1, .mBitsPerChannel = 16,
	};
	static int16_t samples[4800];
	ExtAudioFileRef file = NULL;
	uint64_t sent = 0;
	int fd, peak = 0, waits = 0;
	const char *end = "all of it";

	if (file_read == NULL) {
		void *toolbox = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY);

		file_open = dlsym(toolbox, "ExtAudioFileOpenURL");
		file_dispose = dlsym(toolbox, "ExtAudioFileDispose");
		file_set = dlsym(toolbox, "ExtAudioFileSetProperty");
		file_read = dlsym(toolbox, "ExtAudioFileRead");
	}
	if (file_open == NULL || file_dispose == NULL || file_set == NULL || file_read == NULL || url == nil ||
	    file_open((__bridge CFURLRef)url, &file) != noErr ||
	    file_set(file, kExtAudioFileProperty_ClientDataFormat, sizeof(format), &format) != noErr) {
		say("recording: THE NOTICE CANNOT BE READ (%s): the other side does not hear it, and the kernel ends the recording",
		    url ? url.lastPathComponent.UTF8String : "no file");
		if (file != NULL) {
			file_dispose(file);
		}
		return;
	}
	fd = open("/dev/hakios-callnote", O_WRONLY | O_NONBLOCK);
	if (fd < 0) {
		say("recording: THE NOTICE HAS NO WAY INTO THE UPLINK (%s): the kernel ends the recording", strerror(errno));
	}
	while (fd >= 0) {
		AudioBufferList list = { 1, { { 1, sizeof(samples), samples } } };
		UInt32 frames = sizeof(samples) / sizeof(samples[0]), at = 0;

		if (file_read(file, &frames, &list) != noErr || frames == 0) {
			break;
		}
		for (UInt32 i = 0; i < frames; i++) {
			peak = MAX(peak, abs(samples[i]));
		}
		while (at < frames && __atomic_load_n(&rec_note_now, __ATOMIC_ACQUIRE) == mine) {
			ssize_t n = write(fd, samples + at, (frames - at) * 2);

			if (n < 0 && errno != EINTR && errno != EAGAIN) {
				end = strerror(errno);
				break;
			}
			at += n > 0 ? (UInt32)n / 2 : 0;
			waits = n > 0 ? 0 : waits + 1;
			if (waits > 150) {
				end = "the uplink takes no more";
				break;
			}
			if (n <= 0) {
				usleep(20000);
			}
		}
		sent += at;
		if (at < frames) {
			if (__atomic_load_n(&rec_note_now, __ATOMIC_ACQUIRE) != mine) {
				end = "stopped by iOS";
			}
			break;
		}
	}
	if (fd >= 0) {
		close(fd);
		say("recording: the notice into the uplink: %llu ms, peak %d of 32768: %s", sent / 48, peak, end);
	}
	file_dispose(file);
}

static IMP rec_play_was, rec_stop_was, rec_mode_was;
static char rec_asked, rec_noted;       /* (marks: a session asked to be mixed into the microphone; a player that is the notice's) */
static uint64_t rec_asked_at;

/* callservicesd asks for this right before it plays the notice, and for nothing else. Whether iOS's audio grants it here is no matter */
static BOOL
rec_mode(id self, SEL _cmd, NSInteger mode, NSError **error)
{
	NSError *why = nil;
	BOOL ok = ((BOOL (*)(id, SEL, NSInteger, NSError **))rec_mode_was)(self, _cmd, mode, &why);

	objc_setAssociatedObject(self, &rec_asked, mode == 1 ? @YES : nil, OBJC_ASSOCIATION_RETAIN);
	__atomic_store_n(&rec_asked_at, mode == 1 ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0, __ATOMIC_RELEASE);
	say("recording: iOS asks for microphone injection %ld: %s", (long)mode, ok ? "granted" : why ? why.description.UTF8String : "refused");
	if (error != NULL) {
		*error = why;
	}
	return ok;
}

static bool
rec_is_notice(id player)
{
	id session = [player respondsToSelector:@selector(audioSession)] ? [player audioSession] : nil;
	uint64_t at = __atomic_load_n(&rec_asked_at, __ATOMIC_ACQUIRE);

	return (session != nil && objc_getAssociatedObject(session, &rec_asked) != nil) ||
	    (at != 0 && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - at < NSEC_PER_SEC);
}

static BOOL
rec_play(id self, SEL _cmd)
{
	bool notice = rec_is_notice(self);
	BOOL ok;

	if (notice) {
		uint32_t mine = __atomic_add_fetch(&rec_note_now, 1, __ATOMIC_ACQ_REL);
		NSURL *url = [self url];

		objc_setAssociatedObject(self, &rec_noted, @YES, OBJC_ASSOCIATION_RETAIN);
		dispatch_async(rec_notes, ^{
			@autoreleasepool {
				rec_note_play(url, mine);
			}
		});
	}
	ok = ((BOOL (*)(id, SEL))rec_play_was)(self, _cmd);
	say("recording: iOS plays %s: its own player %s", notice ? "the notice" : "a sound that is no notice", ok ? "runs" : "DOES NOT RUN");
	return ok;
}

static void
rec_stop(id self, SEL _cmd)
{
	if (objc_getAssociatedObject(self, &rec_noted) != nil) {
		__atomic_add_fetch(&rec_note_now, 1, __ATOMIC_ACQ_REL);
	}
	((void (*)(id, SEL))rec_stop_was)(self, _cmd);
}

/* ---- why the button is as it is (only logged) ----------------------------------------------------------------------------- */

static IMP rec_available_was;

static int
rec_available(id self, SEL _cmd)
{
	static NSString *told;
	int answer = ((int (*)(id, SEL))rec_available_was)(self, _cmd);
	NSError *allowed = [self respondsToSelector:@selector(recordingAllowedError)] ? [self recordingAllowedError] : nil;
	NSError *disabled = [self respondsToSelector:@selector(recordingDisabledError)] ? [self recordingDisabledError] : nil;
	NSString *is = [NSString stringWithFormat:@"%d; not allowed now: %@ %ld; disabled: %@ %ld", answer, allowed.domain ?: @"no error",
	    (long)allowed.code, disabled.domain ?: @"no error", (long)disabled.code];

	@synchronized (rec_notes) {
		if (![is isEqualToString:told]) {
			told = is;
			say("recording: the button (3 = it can be pressed): %s", is.UTF8String);
		}
	}
	return answer;
}

/* once, as callservicesd's call source manager is made */
static void
rec_install(void)
{
	char args[2048] = " ";
	size_t size = sizeof(args) - 2;
	Class player, call = objc_getClass("CSDCall"), eligibility = objc_getClass("TUEligibilityChecker");
	Method play, stop, mode, available;
	SEL eligible = sel_registerName("isCallRecordingEligible");

	if (sysctlbyname("kern.bootargs", args + 1, &size, NULL, 0) != 0 || strstr(args, " voice_rec=3") == NULL) {
		return;
	}
	rec_notes = dispatch_queue_create("hakios.calls.notice", DISPATCH_QUEUE_SERIAL);
	dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_LAZY);
	player = objc_getClass("AVAudioPlayer");
	play = player ? class_getInstanceMethod(player, @selector(play)) : NULL;
	stop = player ? class_getInstanceMethod(player, @selector(stop)) : NULL;
	mode = class_getInstanceMethod(objc_getClass("AVAudioSession"), sel_registerName("setPreferredMicrophoneInjectionMode:error:"));
	if (play == NULL || stop == NULL || mode == NULL || strcmp(method_getTypeEncoding(mode), "B32@0:8q16^@24") != 0) {
		say("recording: no AVAudioPlayer, or no microphone injection: the notice could not be sent: recording is not offered");
		return;
	}
	rec_mode_was = method_setImplementation(mode, (IMP)rec_mode);
	rec_play_was = method_setImplementation(play, (IMP)rec_play);
	rec_stop_was = method_setImplementation(stop, (IMP)rec_stop);
	available = call ? class_getInstanceMethod(call, sel_registerName("recordingAvailability")) : NULL;
	if (available != NULL && strcmp(method_getTypeEncoding(available), "i16@0:8") == 0) {
		rec_available_was = method_setImplementation(available, (IMP)rec_available);
	}
	rec_on = true;
	say("recording: voice_rec=3: this phone's region is %s", eligibility == Nil || class_getClassMethod(eligibility, eligible) == NULL ? "not known" :
	    ((BOOL (*)(id, SEL))objc_msgSend)(eligibility, eligible) ? "eligible" : "NOT ELIGIBLE");
}
