/*
 * libhakios-calls.dylib: phone calls for iOS from the phone's own modem, built into the system (the kernel puts it into
 * callservicesd: etc/inject.conf). 2026-12-10, iOS 27 (24A437), CALLS route 1 step 2 (the owner's choice 12-09: own pieces
 * now, the real CommCenter later).
 *
 * On a real iPhone, CommCenter is a CallKit provider ("com.apple.coretelephony"): it reports the modem's calls to
 * callservicesd (reportNewIncomingCallWithUUID: -> the ringing screen; the Phone app's dial -> CXStartCallAction to it). There
 * is no CommCenter here, so this library is that provider, IN callservicesd: an in-process call source (CXInProcessCallSource,
 * as callservicesd's own FaceTime one) with the identifier "com.apple.coretelephony", added to callservicesd's call source
 * manager (CXCallSourceManager, caught as it is made), and a CXInProcessProvider on it whose delegate is ours.
 *
 * The modem's side is the kernel's /dev/hakios-voice (drivers/board/mpss.c, "(2026-12-09, ims10)"; needs ims=1):
 *   read  "C <id> <state> <direction> <type> <mode> <number or ->"  state 1 originating 2 incoming 3 conversation
 *         4 cc in progress 5 alerting 6 hold 7 waiting 8 disconnecting 9 end 10 setup; direction 1 out 2 in
 *         "R <message> <result> <error> <id or ->"  the modem's answer to a command (0x20 dial, 0x21 end, 0x22 answer)
 *   write "D <number>" dial, "A <id>" answer, "E <id>" end, "T <id> <digit>" keypad tone on, "U <id>" off, "S 0/1" earpiece /
 *         loudspeaker, "M 0/1" microphone on / muted, "H <sim>" that SIM's calls exchanged (active <-> held or waiting)
 * (2026-12-22, two SIMs) the second SIM's calls have ids from 101 on, everywhere; "D <number>" goes over the SIM chosen in
 * Settings (kern.hakios.cellular_voice_line), "D1 <number>" and "D2 <number>" over that one. iOS knows the SIMs as our provider's
 * sender identities (identities(), below): with two of them its own Phone app shows which one a call uses and lets one be picked.
 * read every 150 ms (the device never waits). The call's audio is the kernel's own (the audio DSP's voice graphs).
 *
 * Lines on /dev/console: "hakios-calls: ...". Phone numbers are never logged (digit count only).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <notify.h>
#include <stdarg.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* CallKit's methods, as the library sends them (CallKit is in callservicesd already; nothing is linked) */
@interface NSObject (HKCallKit)
- (id)initWithIdentifier:(NSString *)identifier bundleIdentifier:(NSString *)bundleIdentifier;
- (id)initWithUniqueIdentifier:(NSString *)identifier name:(NSString *)name;
- (id)initWithConfiguration:(id)configuration callSource:(id)source;
- (void)setDelegate:(id)delegate queue:(dispatch_queue_t)queue;
- (void)addCallSource:(id)source;
- (id)callSourceWithIdentifier:(NSString *)identifier;
- (id)provider;
- (void)setProvider:(id)provider;
- (id)initWithLocalizedName:(NSString *)name;
- (id)initWithUUID:(NSUUID *)uuid description:(NSString *)description serviceName:(NSString *)service isoCountryCode:(NSString *)country
    handle:(id)handle shortLabel:(NSString *)label;
- (id)initWithUUID:(NSUUID *)uuid account:(id)account;
- (void)setPrioritizedSenderIdentities:(NSOrderedSet *)identities;
- (void)setConfiguration:(id)configuration;
- (void)setLocalSenderIdentityUUID:(NSUUID *)uuid;
- (void)setLocalSenderIdentityAccountUUID:(NSUUID *)uuid;
- (NSUUID *)localSenderIdentityUUID;
- (void)setSupportsVideo:(BOOL)v;
- (void)setSupportsVoicemail:(BOOL)v;
- (void)setSupportsEmergency:(BOOL)v;
- (void)setSupportsAudioOnly:(BOOL)v;
- (void)setSupportsRinging:(BOOL)v;
- (void)setIncludesCallsInRecents:(BOOL)v;
- (void)setMaximumCallGroups:(NSUInteger)n;
- (void)setMaximumCallsPerCallGroup:(NSUInteger)n;
- (void)setSupportedHandleTypes:(NSSet *)types;
- (id)initWithType:(NSInteger)type value:(NSString *)value;
- (void)setRemoteHandle:(id)handle;
- (void)setISOCountryCode:(NSString *)country;
- (NSString *)normalizedValue;
- (void)setHasVideo:(BOOL)v;
- (void)setSupportsHolding:(BOOL)v;
- (void)setSupportsGrouping:(BOOL)v;
- (void)setSupportsUngrouping:(BOOL)v;
- (void)setSupportsDTMF:(BOOL)v;
- (void)reportNewIncomingCallWithUUID:(NSUUID *)uuid update:(id)update completion:(void (^)(NSError *))completion;
- (void)reportCallWithUUID:(NSUUID *)uuid updated:(id)update;
- (BOOL)isMuted;
- (BOOL)isOnHold;
- (void)reportCallWithUUID:(NSUUID *)uuid endedAtDate:(NSDate *)date reason:(NSInteger)reason;
- (void)reportOutgoingCallWithUUID:(NSUUID *)uuid startedConnectingAtDate:(NSDate *)date;
- (void)reportOutgoingCallWithUUID:(NSUUID *)uuid connectedAtDate:(NSDate *)date;
- (NSUUID *)callUUID;
- (id)handle;
- (NSString *)value;
- (NSString *)digits;
- (void)fulfill;
- (void)fail;
- (id)delegate;
- (dispatch_queue_t)queue;
- (void)setSupportsRecording:(BOOL)v;
- (void)setCallTokens:(id)tokens;
@end

#define CX_HANDLE_PHONE_NUMBER  2
#define SIMS_COUNTRY            @"cn"           /* of the SIMs' lines and of the calls over them: the two must go together (domestic()) */
#define CX_ENDED_FAILED         1
#define CX_ENDED_REMOTE         2
#define CX_ENDED_UNANSWERED     3

static void
say(const char *format, ...)
{
	static int said;
	char line[600];
	int n = snprintf(line, sizeof(line), "hakios-calls: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 3000) {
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

#include "../cellular/sims.h"

/* ---- the calls: the modem's id <-> CallKit's UUID ---------------------------------------------------------------- */

#define MAX_CALLS 8
static struct hk_call {
	bool used;
	unsigned id;                    /* the modem's (1..); 0 = an outgoing one not yet numbered by the modem */
	__strong NSUUID *uuid;
	int state, direction;
	bool connecting_told, connected, ended_by_us;
	unsigned rec_ticks;             /* polls since it connected (rec_tick) */
	bool rec_done;
	__strong id hold_action;        /* iOS's CXSetHeldCallAction, until the modem has answered (settle_holds) */
} calls[MAX_CALLS];

static dispatch_queue_t queue;          /* everything of ours, and the provider's delegate, on this one */
static id manager, source, provider;    /* callservicesd's CXCallSourceManager; our CXInProcessCallSource, CXInProcessProvider */
static int voice = -1;                  /* /dev/hakios-voice */

static struct hk_call *
call_by_id(unsigned id)
{
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].used && calls[i].id == id) {
			return &calls[i];
		}
	}
	return NULL;
}

static struct hk_call *
call_by_uuid(NSUUID *uuid)
{
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].used && [calls[i].uuid isEqual:uuid]) {
			return &calls[i];
		}
	}
	return NULL;
}

static struct hk_call *
call_new(unsigned id, NSUUID *uuid, int direction)
{
	for (int i = 0; i < MAX_CALLS; i++) {
		if (!calls[i].used) {
			calls[i] = (struct hk_call){ .used = true, .id = id, .direction = direction };
			calls[i].uuid = uuid;
			return &calls[i];
		}
	}
	return NULL;
}

static void
call_forget(struct hk_call *c)
{
	if (c->hold_action != nil) {
		[c->hold_action fail];          /* (the call is gone: nothing to hold) */
		c->hold_action = nil;
	}
	c->uuid = nil;
	c->used = false;
}

/* a command to the kernel (one line) */
static bool
voice_write(const char *format, ...)
{
	char line[80];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line) - 1, format, ap);
	va_end(ap);
	if (voice < 0 || n <= 0) {
		say("command NOT written: /dev/hakios-voice is not open");
		return false;
	}
	line[n++] = '\n';
	if (write(voice, line, (size_t)n) != n) {
		say("command %c NOT taken by the kernel: %s", line[0], strerror(errno));
		return false;
	}
	return true;
}

/*
 * ---- hold and call waiting (2026-12-22) ----
 *
 * The modem has one command for all of it ("H": hold the active call, accept the waiting or held one). iOS asks piece by piece:
 * "hold & accept" is a hold and an answer, a swap is a hold and a hold's end. So a hold is not sent at once: a moment later
 * (settle_holds), when the other piece is there too, one "H" does both. The modem's answer completes iOS's actions.
 */
#define STATE_ACTIVE    3
#define STATE_HOLD      6
#define STATE_WAITING   7
static bool exchanging;                 /* an "H" is with the modem */

static unsigned
sim_of(const struct hk_call *c)
{
	return c->id > 100 ? 2 : 1;
}

static void holds_done(bool ok);

static bool
holds_exchange(const struct hk_call *c)
{
	static unsigned count;
	unsigned mine = ++count;

	exchanging = voice_write("H %u", sim_of(c));
	if (exchanging) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), queue, ^{
			if (exchanging && mine == count) {
				say("the modem never answered the hold");
				holds_done(false);
			}
		});
	}
	return exchanging;
}

/* the modem has answered "H" (or it never will) */
static void
holds_done(bool ok)
{
	exchanging = false;
	for (int i = 0; i < MAX_CALLS; i++) {
		id action = calls[i].hold_action;

		if (calls[i].used && action != nil) {
			calls[i].hold_action = nil;
			say("call %u: %s: %s", calls[i].id, [action isOnHold] ? "hold" : "hold ended", ok ? "DONE" : "REFUSED by the modem");
			ok ? [action fulfill] : [action fail];
		}
	}
}

static void
settle_holds(int tries)
{
	struct hk_call *todo = NULL, *waiting = NULL;

	if (exchanging) {
		return;         /* (its answer completes them) */
	}
	for (int i = 0; i < MAX_CALLS; i++) {
		struct hk_call *c = &calls[i];

		if (!c->used) {
			continue;
		}
		if (c->state == STATE_WAITING) {
			waiting = c;
		}
		if (c->hold_action != nil) {
			BOOL hold = [c->hold_action isOnHold];

			if ((hold && c->state == STATE_HOLD) || (!hold && c->state == STATE_ACTIVE)) {
				[c->hold_action fulfill];       /* (so already) */
				c->hold_action = nil;
			} else if (c->state == STATE_ACTIVE || c->state == STATE_HOLD) {
				todo = c;
			} else {
				say("call %u: in state %d, not one to hold", c->id, c->state);
				[c->hold_action fail];
				c->hold_action = nil;
			}
		}
	}
	if (todo == NULL) {
		return;
	}
	if (waiting != NULL) {
		/* "H" would take the waiting call too: only iOS's answer to it may do that (performAnswerCallAction) */
		if (tries < 5) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), queue, ^{
				settle_holds(tries + 1);
			});
		} else {
			say("call %u: not held: another one is waiting and iOS has not answered it", todo->id);
			holds_done(false);
		}
		return;
	}
	if (!holds_exchange(todo)) {
		holds_done(false);
	}
}

/*
 * ---- the SIMs as iOS's Phone app knows them (2026-12-22) ----
 *
 * CommCenter's provider has a "sender identity" for each line (CXSenderIdentity: a UUID, the line's name, its number). From them
 * iOS has the letter beside a call, "Primary" on the ringing screen, the line's row above the keypad and in a contact. The UUID
 * is the subscription's, the same as in components/cellular/cellular.m (CoreTelephony's own for a slot). The first one is what
 * iOS dials over when nobody picks: the one chosen in Settings. With one SIM there is none, as before.
 */
static id configuration;                /* ours, told again when a SIM changes */

static id
identity(int line)
{
	Class account = objc_getClass("CXAccount"), sender = objc_getClass("CXSenderIdentity");
	NSString *name = sim_name(line), *number = sim_number(line);
	NSString *network = sims_string(line ? "kern.hakios.cellular2_operator" : "kern.hakios.cellular_operator");
	id handle = number ? [[objc_getClass("CXHandle") alloc] initWithType:CX_HANDLE_PHONE_NUMBER value:number] : nil;
	NSRange first = [name rangeOfComposedCharacterSequenceAtIndex:0];
	id made;

	if (sim_uuid(line) == nil || ![account instancesRespondToSelector:@selector(initWithUUID:description:serviceName:isoCountryCode:handle:shortLabel:)] ||
	    ![sender instancesRespondToSelector:@selector(initWithUUID:account:)]) {
		return nil;
	}
	made = [[account alloc] initWithUUID:sim_uuid(line) description:name serviceName:network ?: name isoCountryCode:SIMS_COUNTRY handle:handle
	    shortLabel:[name substringWithRange:first]];
	return made ? [[sender alloc] initWithUUID:sim_uuid(line) account:made] : nil;
}

/* told iOS when there are two SIMs, and again when one is renamed, gets its number, or another is chosen for calls */
static void
identities(bool now)
{
	static NSString *told;
	bool two = two_sims();
	int chosen = two && sims_int("kern.hakios.cellular_voice_line") == 1;
	NSString *is;
	id one, other;

	if (!two && told == nil) {
		return;
	}
	/* (not the networks' names: they come and go with the signal, and each time the Phone app would start over) */
	is = !two ? @"one" : [NSString stringWithFormat:@"%d %@ %@ %@ %@", chosen, sim_name(0), sim_name(1), sim_number(0), sim_number(1)];
	if ([is isEqualToString:told] || ![configuration respondsToSelector:@selector(setPrioritizedSenderIdentities:)]) {
		return;
	}
	one = two ? identity(chosen) : nil;
	other = two ? identity(!chosen) : nil;
	if (two && (one == nil || other == nil)) {
		say("two SIMs: no sender identities can be made: the Phone app shows no line");
		told = is;
		return;
	}
	told = is;
	[configuration setPrioritizedSenderIdentities:two ? [NSOrderedSet orderedSetWithObjects:one, other, nil] : [NSOrderedSet orderedSet]];
	if (!now) {
		[provider setConfiguration:configuration];
	}
	say("two SIMs: the Phone app is told of %d lines, SIM %d first", two ? 2 : 0, chosen + 1);
}

static void
say_line(id update, int line)
{
	if (two_sims() && [update respondsToSelector:@selector(setLocalSenderIdentityUUID:)]) {
		[update setLocalSenderIdentityUUID:sim_uuid(line)];
		if ([update respondsToSelector:@selector(setLocalSenderIdentityAccountUUID:)]) {
			[update setLocalSenderIdentityAccountUUID:sim_uuid(line)];
		}
	}
}

#include "recording.h"

/* ---- what the modem says ------------------------------------------------------------------------------------------- */

static void
call_line(unsigned cid, int state, int direction, const char *number)
{
	struct hk_call *c = call_by_id(cid);

	if (c == NULL && direction == 1) {
		/* a call we dialed: the oldest outgoing one the modem has not numbered yet */
		for (int i = 0; i < MAX_CALLS && c == NULL; i++) {
			if (calls[i].used && calls[i].id == 0 && calls[i].direction == 1) {
				c = &calls[i];
				c->id = cid;
				say("call %u = the one iOS dialed", cid);
				if (two_sims() && [provider respondsToSelector:@selector(reportCallWithUUID:updated:)]) {
					/* (the SIM it really went over: the kernel may take the other for an emergency number) */
					id update = [[objc_getClass("CXCallUpdate") alloc] init];

					say_line(update, cid > 100);
					[provider reportCallWithUUID:c->uuid updated:update];
				}
			}
		}
	}
	if (c == NULL && (state == 2 || state == 7) && direction == 2) {
		/* a new incoming call: to iOS, which rings */
		NSUUID *uuid = [NSUUID UUID];
		id update = [[objc_getClass("CXCallUpdate") alloc] init];
		NSString *value = strcmp(number, "-") ? @(number) : @"";

		c = call_new(cid, uuid, 2);
		if (c == NULL) {
			say("call %u: no room (%d calls)", cid, MAX_CALLS);
			return;
		}
		[update setRemoteHandle:[[objc_getClass("CXHandle") alloc] initWithType:CX_HANDLE_PHONE_NUMBER value:value]];
		/* (without a country callservicesd makes no normalized number of the caller's: see domestic()) */
		if ([update respondsToSelector:@selector(setISOCountryCode:)]) {
			[update setISOCountryCode:SIMS_COUNTRY];
		}
		[update setHasVideo:NO];
		[update setSupportsHolding:YES];
		[update setSupportsGrouping:NO];
		[update setSupportsUngrouping:NO];
		[update setSupportsDTMF:YES];
		say_line(update, cid > 100);
		say("call %u: INCOMING over SIM %d (%zu digits): reported to iOS", cid, cid > 100 ? 2 : 1, strlen(number));
		[provider reportNewIncomingCallWithUUID:uuid update:update completion:^(NSError *error) {
			if (error != nil) {
				say("call %u: iOS REFUSED the incoming call: %s", cid, error.description.UTF8String);
				dispatch_async(queue, ^{
					struct hk_call *gone = call_by_id(cid);

					if (gone != NULL) {
						gone->ended_by_us = true;
					}
					voice_write("E %u", cid);
				});
			} else {
				say("call %u: iOS took the incoming call (ringing)", cid);
			}
		}];
	}
	if (c == NULL) {
		if (state != 9) {
			say("call %u: state %d, direction %d: not one of ours", cid, state, direction);
		}
		return;
	}
	c->state = state;
	if (c->direction == 1 && !c->connecting_told && (state == 1 || state == 4 || state == 5 || state == 10)) {
		c->connecting_told = true;
		[provider reportOutgoingCallWithUUID:c->uuid startedConnectingAtDate:[NSDate date]];
		say("call %u: connecting (told iOS)", cid);
	}
	if (state == 3 && !c->connected) {
		c->connected = true;
		if (c->direction == 1) {
			id update = [[objc_getClass("CXCallUpdate") alloc] init];

			[provider reportOutgoingCallWithUUID:c->uuid connectedAtDate:[NSDate date]];
			/* (an incoming call says this as it is reported) */
			[update setSupportsHolding:YES];
			[update setSupportsDTMF:YES];
			say_line(update, cid > 100);
			if ([provider respondsToSelector:@selector(reportCallWithUUID:updated:)]) {
				[provider reportCallWithUUID:c->uuid updated:update];
			}
		}
		say("call %u: CONNECTED", cid);
	}
	if (state == 9) {
		if (!c->ended_by_us) {
			NSInteger reason = c->connected ? CX_ENDED_REMOTE : c->direction == 2 ? CX_ENDED_UNANSWERED : CX_ENDED_FAILED;

			[provider reportCallWithUUID:c->uuid endedAtDate:[NSDate date] reason:reason];
			say("call %u: ENDED by the other side or the network (told iOS, reason %ld)", cid, (long)reason);
		} else {
			say("call %u: ended (as iOS asked)", cid);
		}
		call_forget(c);
	}
}

static void
answer_line(unsigned message, unsigned result, unsigned error, const char *id_text)
{
	say("the modem answers %#x: result %u, error %u, call %s", message, result, error, id_text);
	if (message == 0x31) {
		holds_done(result == 0);
	}
	if (message == 0x20 && result != 0) {
		/* the dial was refused: the outgoing call the modem never numbered fails */
		for (int i = 0; i < MAX_CALLS; i++) {
			if (calls[i].used && calls[i].id == 0 && calls[i].direction == 1) {
				[provider reportCallWithUUID:calls[i].uuid endedAtDate:[NSDate date] reason:CX_ENDED_FAILED];
				say("the dial FAILED (error %u): told iOS", error);
				call_forget(&calls[i]);
				break;
			}
		}
	}
}

static void
voice_poll(void)
{
	static char pending[2048];
	static size_t have;
	ssize_t n;

	if (voice < 0) {
		voice = open("/dev/hakios-voice", O_RDWR | O_NONBLOCK);
		if (voice < 0) {
			static int told;

			if (!told++) {
				say("/dev/hakios-voice cannot be opened (%s): no modem calls (needs ims=1 and a kernel with it at 0666)",
				    strerror(errno));
			}
			return;
		}
		say("/dev/hakios-voice open");
		voice_write("Q");       /* the calls there are now */
	}
	while ((n = read(voice, pending + have, sizeof(pending) - 1 - have)) > 0) {
		char *line, *end;

		have += (size_t)n;
		pending[have] = 0;
		line = pending;
		while ((end = strchr(line, '\n')) != NULL) {
			unsigned id, state, direction, type, mode, message, result, error;
			char number[64], id_text[16];

			*end = 0;
			if (sscanf(line, "C %u %u %u %u %u %63s", &id, &state, &direction, &type, &mode, number) == 6) {
				call_line(id, (int)state, (int)direction, number);
			} else if (sscanf(line, "R %x %u %u %15s", &message, &result, &error, id_text) == 4) {
				answer_line(message, result, error, id_text);
			}
			line = end + 1;
		}
		have = strlen(line);
		memmove(pending, line, have + 1);
		if (have >= sizeof(pending) - 1) {
			have = 0;
		}
	}
	rec_tick();
}

/* ---- what iOS asks (the provider's delegate) ----------------------------------------------------------------------- */

@interface HKCallsDelegate : NSObject
@end

@implementation HKCallsDelegate

- (void)providerDidReset:(id)p
{
	say("iOS reset the provider: every call forgotten");
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].used && calls[i].id != 0) {
			voice_write("E %u", calls[i].id);
		}
		call_forget(&calls[i]);
	}
}

- (void)providerDidBegin:(id)p
{
	say("the provider has begun");
}

- (void)provider:(id)p performStartCallAction:(id)action
{
	NSString *value = [[action handle] value];
	char number[49];
	size_t n = 0;
	int sim = 0;                    /* the one picked in the Phone app; 0: as Settings has it */

	for (NSUInteger i = 0; i < value.length && n < sizeof(number) - 1; i++) {
		unichar ch = [value characterAtIndex:i];

		if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '*' || ch == '#') {
			number[n++] = (char)ch;
		}
	}
	number[n] = 0;
	if (two_sims() && [action respondsToSelector:@selector(localSenderIdentityUUID)]) {
		NSUUID *picked = [action localSenderIdentityUUID];

		sim = [picked isEqual:sim_uuid(0)] ? 1 : [picked isEqual:sim_uuid(1)] ? 2 : 0;
	}
	say("iOS DIALS (%zu digits)%s", n, sim == 1 ? " over SIM 1" : sim == 2 ? " over SIM 2" : "");
	if (n == 0 || call_new(0, [action callUUID], 1) == NULL || !(sim ? voice_write("D%d %s", sim, number) : voice_write("D %s", number))) {
		struct hk_call *c = call_by_uuid([action callUUID]);

		if (c != NULL) {
			call_forget(c);
		}
		[action fail];
		return;
	}
	[action fulfill];
}

- (void)provider:(id)p performAnswerCallAction:(id)action
{
	struct hk_call *c = call_by_uuid([action callUUID]);

	if (c == NULL || c->id == 0 || !(c->state == STATE_WAITING ? holds_exchange(c) : voice_write("A %u", c->id))) {
		say("iOS answers a call that is not there");
		[action fail];
		return;
	}
	say("iOS ANSWERS call %u", c->id);
	[action fulfill];
}

- (void)provider:(id)p performEndCallAction:(id)action
{
	struct hk_call *c = call_by_uuid([action callUUID]);

	if (c == NULL) {
		say("iOS ends a call that is not there");
		[action fulfill];
		return;
	}
	c->ended_by_us = true;
	if (c->id != 0) {
		say("iOS ENDS call %u (%s)", c->id, c->direction == 2 && !c->connected ? "declined" : "hung up");
		voice_write("E %u", c->id);
	} else {
		say("iOS ends the call it is dialing before the modem numbered it");
		call_forget(c);
	}
	[action fulfill];
}

- (void)provider:(id)p performSetHeldCallAction:(id)action
{
	struct hk_call *c = call_by_uuid([action callUUID]);

	if (c == NULL || c->id == 0) {
		say("iOS holds a call that is not there");
		[action fail];
		return;
	}
	say("iOS asks: call %u %s", c->id, [action isOnHold] ? "ON HOLD" : "off hold");
	if (c->hold_action != nil) {
		[c->hold_action fail];
	}
	c->hold_action = action;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), queue, ^{
		settle_holds(0);
	});
}

- (void)provider:(id)p performSetMutedCallAction:(id)action
{
	BOOL muted = [action isMuted];

	say("iOS asks: the microphone %s", muted ? "MUTED" : "on");
	voice_write("M %d", muted ? 1 : 0) ? [action fulfill] : [action fail];
}

- (void)provider:(id)p performPlayDTMFCallAction:(id)action
{
	struct hk_call *c = call_by_uuid([action callUUID]);
	NSString *digits = [action digits];

	if (c == NULL || c->id == 0) {
		[action fail];
		return;
	}
	for (NSUInteger i = 0; i < digits.length; i++) {
		unichar ch = [digits characterAtIndex:i];

		if ((ch >= '0' && ch <= '9') || ch == '*' || ch == '#') {
			unsigned id = c->id;

			voice_write("T %u %c", id, (char)ch);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(150 + 200 * i) * NSEC_PER_MSEC), queue, ^{
				voice_write("U %u", id);
			});
		}
	}
	[action fulfill];
}

- (void)provider:(id)p timedOutPerformingAction:(id)action
{
	say("iOS: an action timed out: %s", NSStringFromClass([action class]).UTF8String);
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].hold_action == action) {
			calls[i].hold_action = nil;
			exchanging = false;
		}
	}
}

- (void)provider:(id)p didActivateAudioSession:(id)session
{
	say("iOS activated the call's audio session");
}

- (void)provider:(id)p didDeactivateAudioSession:(id)session
{
	say("iOS deactivated the call's audio session");
}

@end

static HKCallsDelegate *calls_delegate;

/*
 * ---- trace of callservicesd's way from "answer" to the provider (12-11, all286) ---------------------------------------
 * all285's first incoming call rang on iOS, but the answer tap never reached performAnswerCallAction (nothing logged, the
 * modem never asked). Each step of the way says what it got: class names only (a request or a call can carry the number).
 */
static const char *
trace_what(id a)
{
	static char text[300];

	if (a == nil) {
		return "nil";
	}
	if ([a respondsToSelector:@selector(actions)]) {
		NSMutableArray *names = [NSMutableArray array];

		for (id action in [a performSelector:@selector(actions)]) {
			[names addObject:NSStringFromClass([action class])];
		}
		snprintf(text, sizeof(text), "%s [%s]", object_getClassName(a), [names componentsJoinedByString:@","].UTF8String);
		return text;
	}
	if ([a respondsToSelector:@selector(identifier)] && [a isKindOfClass:objc_getClass("CXCallSource")]) {
		snprintf(text, sizeof(text), "%s \"%s\" connected %d%s", object_getClassName(a),
		    [[a performSelector:@selector(identifier)] description].UTF8String,
		    (int)((BOOL (*)(id, SEL))objc_msgSend)(a, sel_registerName("isConnected")), a == source ? " (OURS)" : "");
		return text;
	}
	if ([a isKindOfClass:[NSString class]]) {
		snprintf(text, sizeof(text), "\"%s\"", [(NSString *)a UTF8String]);
		return text;
	}
	return object_getClassName(a);
}

#define TRACE0(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd)                                                                           \
	{                                                                                                                 \
		say("trace: -[%s %s]", cls, sel);                                                                         \
		((void (*)(id, SEL))tag##_was)(self, _cmd);                                                               \
	}
#define TRACE1(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a)                                                                     \
	{                                                                                                                 \
		say("trace: -[%s %s] self %s, arg %s", cls, sel, object_getClassName(self), trace_what(a));               \
		((void (*)(id, SEL, id))tag##_was)(self, _cmd, a);                                                        \
	}
#define TRACE2(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a, id b)                                                               \
	{                                                                                                                 \
		char first[300];                                                                                          \
		strlcpy(first, trace_what(a), sizeof(first));                                                             \
		say("trace: -[%s %s] %s / %s", cls, sel, first, trace_what(b));                                           \
		((void (*)(id, SEL, id, id))tag##_was)(self, _cmd, a, b);                                                 \
	}
#define TRACE3(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a, id b, id c)                                                         \
	{                                                                                                                 \
		char first[300];                                                                                          \
		strlcpy(first, trace_what(a), sizeof(first));                                                             \
		say("trace: -[%s %s] %s / %s", cls, sel, first, trace_what(b));                                           \
		((void (*)(id, SEL, id, id, id))tag##_was)(self, _cmd, a, b, c);                                          \
	}
#define TRACE4(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a, id b, id c, id d)                                                   \
	{                                                                                                                 \
		char first[300];                                                                                          \
		strlcpy(first, trace_what(a), sizeof(first));                                                             \
		say("trace: -[%s %s] %s / %s", cls, sel, first, trace_what(b));                                           \
		((void (*)(id, SEL, id, id, id, id))tag##_was)(self, _cmd, a, b, c, d);                                   \
	}

TRACE1(t_csc_answer, "CSDCallStateController", "answerCallWithRequest:")
TRACE1(t_call_answer, "CSDProviderCall", "answerWithRequest:")
TRACE4(t_pds_answer, "CSDProviderCallDataSource", "answerCall:withRequest:whileDisconnectingCalls:andHoldingCalls:")
TRACE2(t_pds_perform, "CSDProviderCallDataSource", "_performRequestedTransaction:onCallSource:")
TRACE3(t_pds_process, "CSDProviderCallDataSource", "_processRequestedTransaction:fromCallSource:completion:")
TRACE2(t_m_add, "CXCallSourceManager", "addAction:toUncommittedTransactionForCallSourceWithIdentifier:")
TRACE0(t_m_commit, "CXCallSourceManager", "commitUncommittedTransactions")
TRACE1(t_src_commit, "CXCallSource", "commitTransaction:")
TRACE1(t_ipsrc_commit, "CXInProcessCallSource", "commitTransaction:")
TRACE1(t_prov_commit, "CXProvider", "commitTransaction:")
/*
 * (12-11, all287) all286: the answer reached -[CXProvider performAction:] on OUR provider, but our delegate's
 * performAnswerCallAction never ran. Here: what delegate the provider has, whether it answers to the selector, and -- for
 * our provider -- if the action is still not done 500 ms later, our delegate is given it directly.
 */
static IMP t_prov_perform_was;
static void
t_prov_perform_fn(id self, SEL _cmd, id action)
{
	id delegate = [self respondsToSelector:@selector(delegate)] ? [self valueForKey:@"delegate"] : nil;
	const char *name = object_getClassName(action);
	SEL wanted = NULL;

	if (strcmp(name, "CXAnswerCallAction") == 0) {
		wanted = sel_registerName("provider:performAnswerCallAction:");
	} else if (strcmp(name, "CXEndCallAction") == 0) {
		wanted = sel_registerName("provider:performEndCallAction:");
	} else if (strcmp(name, "CXStartCallAction") == 0) {
		wanted = sel_registerName("provider:performStartCallAction:");
	} else if (strcmp(name, "CXPlayDTMFCallAction") == 0) {
		wanted = sel_registerName("provider:performPlayDTMFCallAction:");
	} else if (strcmp(name, "CXSetMutedCallAction") == 0) {
		wanted = sel_registerName("provider:performSetMutedCallAction:");
	} else if (strcmp(name, "CXSetHeldCallAction") == 0) {
		wanted = sel_registerName("provider:performSetHeldCallAction:");
	}
	if (self == provider) {
		say("iOS asks %s (CallKit sees delegate %s)", name, delegate ? object_getClassName(delegate) : "nil");
	}
	((void (*)(id, SEL, id))t_prov_perform_was)(self, _cmd, action);
	/*
	 * (all288) all287 proved it: CallKit's performAction: finds NO delegate on our in-process provider (nil, though
	 * providerDidBegin reached ours), so the action is never performed; given to our delegate, answer and dial work
	 * (owner 12-11 ~03:37: incoming answered, outgoing from the Phone app, hang-up both ways). No wait any more: at once,
	 * on our queue, if CallKit's own has not completed it.
	 */
	if (self == provider && wanted != NULL) {
		dispatch_async(queue, ^{
			if (((BOOL (*)(id, SEL))objc_msgSend)(action, sel_registerName("isComplete"))) {
				return;
			}
			((void (*)(id, SEL, id, id))objc_msgSend)(calls_delegate, wanted, self, action);
		});
	}
}
TRACE3(t_m_timeout, "CXCallSourceManager", "transactionManager:actionTimedOut:forCallSource:")

/*
 * ---- the speaker button (12-11, all290 + kernel sip9) -----------------------------------------------------------------
 * all288: answer and dial work, but the speaker button did nothing (the kernel kept the earpiece). The in-call screen's
 * audio button picks a route in callservicesd: -[CSDRouteController pickRouteWithUniqueIdentifier:...]. The picked route
 * (TURoute) is the loudspeaker (isSpeaker) or the receiver (isReceiver): told to the kernel, "S 1" / "S 0", which switches
 * the top amplifier's output. Any other route (Bluetooth, ...): the earpiece, said in the log. What iOS's own audio session
 * reports as its route is only logged (AVAudioSessionRouteChangeNotification), to compare.
 */
static IMP route_pick_was;

static void
route_pick_fn(id self, SEL _cmd, id identifier, BOOL wait, long long provenance)
{
	id route = nil;
	BOOL speaker = NO, receiver = NO;

	/*
	 * (all291) the in-call screen's pick comes over XPC to -[CSDCallStateController pickLocalRouteWithUniqueIdentifier:...]
	 * (all290 hooked CSDRouteController's pick: a Swift class called from Swift, never through objc_msgSend -- not one line)
	 */
	@try {
		route = [[[self valueForKey:@"localRouteController"] valueForKey:@"routesByUniqueIdentifier"] objectForKey:identifier];
	} @catch (NSException *e) {
		say("the route list could not be read: %s", e.reason.UTF8String ?: "?");
		route = nil;
	}
	if (route != nil && [route respondsToSelector:sel_registerName("isSpeaker")]) {
		speaker = ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker"));
	}
	if (route != nil && [route respondsToSelector:sel_registerName("isReceiver")]) {
		receiver = ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isReceiver"));
	}
	say("iOS picks the audio route \"%s\" (%s, provenance %lld)", [[identifier description] UTF8String],
	    route == nil ? "not in the route list" : speaker ? "THE LOUDSPEAKER" : receiver ? "the receiver" : "another route",
	    provenance);
	if (route == nil && [identifier isKindOfClass:[NSString class]]) {
		/* (all291) not in the list (read failed): by its name, as the log shows it */
		speaker = [(NSString *)identifier rangeOfString:@"speaker" options:NSCaseInsensitiveSearch].location != NSNotFound;
		route = identifier;
	}
	if (route != nil) {
		BOOL on = speaker;

		dispatch_async(queue, ^{
			voice_write("S %d", on ? 1 : 0);
		});
	}
	((void (*)(id, SEL, id, BOOL, long long))route_pick_was)(self, _cmd, identifier, wait, provenance);
}

/* (all292, on our queue) the route iOS's audio system has picked: told to the kernel when it changes */
static int route_last = -1;     /* what the kernel was last told (-1: nothing this call; each call begins on the earpiece) */

static void
route_follow(bool say_it)
{
	int last = route_last;
	static int asked;
	Class avsc = objc_getClass("AVSystemController");
	id controller, picked;
	NSString *text;
	int speaker;

	if (avsc == Nil) {
		if (asked++ == 0) {
			say("no AVSystemController here: the speaker cannot be followed");
		}
		return;
	}
	controller = [avsc performSelector:sel_registerName("sharedAVSystemController")];
	picked = [controller respondsToSelector:sel_registerName("attributeForKey:")] ?
	    [controller performSelector:sel_registerName("attributeForKey:") withObject:@"AVSystemController_PickedRouteAttribute"] : nil;
	text = picked == nil ? @"" : [picked description];
	speaker = [text rangeOfString:@"Speaker" options:NSCaseInsensitiveSearch].location != NSNotFound ? 1 :
	    [text rangeOfString:@"Receiver" options:NSCaseInsensitiveSearch].location != NSNotFound ? 0 : -1;
	if (say_it || speaker != last) {
		NSString *flat = [[text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]
		    componentsJoinedByString:@" "];

		say("iOS's picked route: %s -> %s", flat.length > 300 ? [[flat substringToIndex:300] UTF8String] : flat.UTF8String,
		    speaker == 1 ? "THE LOUDSPEAKER" : speaker == 0 ? "the earpiece" : "neither (left as it is)");
	}
	if (speaker >= 0 && speaker != last) {
		route_last = speaker;
		voice_write("S %d", speaker);
	}
}

/* (all292) every second: while one of our calls is there, iOS's picked route followed; between calls forgotten */
static void
route_tick(void)
{
	static bool told_this_call;
	bool any = false;

	for (int i = 0; i < MAX_CALLS; i++) {
		any = any || calls[i].used;
	}
	if (!any) {
		if (told_this_call) {
			notify_post("org.hakios.calls.idle");   /* (all294: the in-call screen's own routes back to the earpiece) */
		}
		route_last = -1;
		told_this_call = false;
		return;
	}
	/*
	 * (all295 cleanup) the audio system's PickedRoute answered nothing in every call of all292-294 (it offers calls no
	 * routes here): no longer asked. The speaker comes from the in-call screen's picks (speaker_notes).
	 */
	told_this_call = true;
}

static void
route_watch(void)
{
	Class class = objc_getClass("CSDCallStateController");
	Method m = class ? class_getInstanceMethod(class,
	    sel_registerName("pickLocalRouteWithUniqueIdentifier:shouldWaitUntilAvailable:routeSelectionProvenance:")) : NULL;

	if (m == NULL) {
		say("no -[CSDCallStateController pickLocalRouteWithUniqueIdentifier:...]: the speaker button stays without effect");
	} else {
		route_pick_was = method_setImplementation(m, (IMP)route_pick_fn);
	}
	/*
	 * (all292) all291: not one pick reached callservicesd either -- the in-call screen picks its route with iOS's audio
	 * system itself (MediaExperience). So the picked route is ASKED: AVSystemController's PickedRoute attribute, every
	 * second while a call has audio and at each route notification; "Speaker" -> "S 1", "Receiver" -> "S 0".
	 */
	static const char *const route_notes[] = { "AVSystemController_ActiveAudioRouteDidChangeNotification",
		"AVSystemController_PickableRoutesDidChangeNotification", "AVSystemController_PickedRouteDidChangeNotification" };

	for (unsigned i = 0; i < sizeof(route_notes) / sizeof(route_notes[0]); i++) {
		const char *name = route_notes[i];

		[[NSNotificationCenter defaultCenter] addObserverForName:@(name) object:nil queue:nil usingBlock:^(NSNotification *note) {
			say("iOS's audio system: %s", name + 19);
			dispatch_async(queue, ^{
				route_tick();
			});
		}];
	}
	[[NSNotificationCenter defaultCenter] addObserverForName:@"AVAudioSessionRouteChangeNotification" object:nil queue:nil
	    usingBlock:^(NSNotification *note) {
		id session = [objc_getClass("AVAudioSession") performSelector:sel_registerName("sharedInstance")];
		id outputs = [[session valueForKey:@"currentRoute"] valueForKey:@"outputs"];
		NSArray *types = [outputs valueForKey:@"portType"];

		say("iOS's audio session: route now %s (reason %s)", [[types componentsJoinedByString:@","] UTF8String],
		    [[[note.userInfo objectForKey:@"AVAudioSessionRouteChangeReasonKey"] description] UTF8String]);
	}];
}

static void
trace_one(const char *cls, const char *sel, IMP fn, IMP *was)
{
	Class class = objc_getClass(cls);
	Method m = class ? class_getInstanceMethod(class, sel_registerName(sel)) : NULL;

	/* only a method the class itself has (a subclass hook must not replace its superclass's method) */
	if (m != NULL) {
		unsigned count = 0;
		Method *own = class_copyMethodList(class, &count);
		bool mine = false;

		for (unsigned i = 0; i < count; i++) {
			if (own[i] == m) {
				mine = true;
			}
		}
		free(own);
		if (!mine) {
			say("trace: %s has no %s of its own", cls, sel);
			return;
		}
		*was = method_setImplementation(m, fn);
	} else {
		say("trace: NO -[%s %s]", cls, sel);
	}
}

static void
trace_install(void)
{
#define T(tag, cls, sel) trace_one(cls, sel, (IMP)tag##_fn, &tag##_was)
	/* (all288) the action hand-over is needed always; the step-by-step trace only with /hakios/etc/calls-trace present */
	T(t_prov_perform, "CXProvider", "performAction:");
	if (access("/hakios/etc/calls-trace", F_OK) != 0) {
		return;
	}
	T(t_csc_answer, "CSDCallStateController", "answerCallWithRequest:");
	T(t_call_answer, "CSDProviderCall", "answerWithRequest:");
	T(t_pds_answer, "CSDProviderCallDataSource", "answerCall:withRequest:whileDisconnectingCalls:andHoldingCalls:");
	T(t_pds_perform, "CSDProviderCallDataSource", "_performRequestedTransaction:onCallSource:");
	T(t_pds_process, "CSDProviderCallDataSource", "_processRequestedTransaction:fromCallSource:completion:");
	T(t_m_add, "CXCallSourceManager", "addAction:toUncommittedTransactionForCallSourceWithIdentifier:");
	T(t_m_commit, "CXCallSourceManager", "commitUncommittedTransactions");
	T(t_src_commit, "CXCallSource", "commitTransaction:");
	T(t_ipsrc_commit, "CXInProcessCallSource", "commitTransaction:");
	T(t_prov_commit, "CXProvider", "commitTransaction:");
	T(t_m_timeout, "CXCallSourceManager", "transactionManager:actionTimedOut:forCallSource:");
#undef T
}

/* ---- our call source, in callservicesd's manager ------------------------------------------------------------------- */

/*
 * (2026-12-22, cool1: with two SIMs the first incoming call ended callservicesd, and no call rang) -[CSDProviderCall isDomestic] takes the
 * country of the call's line and hands -[TUHandle normalizedValue].UTF8String to PNDecomposeForCountry() unseen; NULL there is a crash.
 * There is no such value for a call whose update names no country, and never one for a caller who withholds the number.
 */
static BOOL (*domestic_was)(id, SEL);
static BOOL
domestic(id self, SEL _cmd)
{
	id handle = [self handle];

	if (![handle respondsToSelector:@selector(normalizedValue)] || [handle normalizedValue] == nil) {
		return NO;
	}
	return domestic_was(self, _cmd);
}

static void
calls_start(void)
{
	Class source_class = objc_getClass("CXInProcessCallSource"), provider_class = objc_getClass("CXInProcessProvider");

	if (source_class == Nil || provider_class == Nil || objc_getClass("CXProviderConfiguration") == Nil) {
		say("no in-process CallKit classes: nothing done");
		return;
	}
	if ([manager callSourceWithIdentifier:@"com.apple.coretelephony"] != nil) {
		say("a com.apple.coretelephony call source is there already (CommCenter?): ours not added");
		return;
	}
	trace_one("CSDProviderCall", "isDomestic", (IMP)domestic, (IMP *)&domestic_was);
	configuration = [[objc_getClass("CXProviderConfiguration") alloc] initWithLocalizedName:@"Phone"];
	[configuration setSupportsVideo:NO];
	[configuration setSupportsVoicemail:YES];
	[configuration setSupportsEmergency:YES];
	[configuration setSupportsAudioOnly:YES];
	[configuration setSupportsRinging:YES];
	[configuration setIncludesCallsInRecents:YES];
	[configuration setMaximumCallGroups:2];
	[configuration setMaximumCallsPerCallGroup:1];
	[configuration setSupportedHandleTypes:[NSSet setWithObject:@(CX_HANDLE_PHONE_NUMBER)]];
	identities(true);
	source = [[source_class alloc] initWithIdentifier:@"com.apple.coretelephony" bundleIdentifier:@"com.apple.CommCenter"];
	if ([source valueForKey:@"queue"] == nil && [manager valueForKey:@"queue"] != nil) {
		[source setValue:[manager valueForKey:@"queue"] forKey:@"queue"];
	}
	[manager addCallSource:source];
	provider = [[provider_class alloc] initWithConfiguration:configuration callSource:source];
	if ([source provider] == nil) {
		[source setProvider:provider];
	}
	calls_delegate = [[HKCallsDelegate alloc] init];
	[provider setDelegate:calls_delegate queue:queue];
	/*
	 * (12-11, all286) "connected", as an XPC source is once its app has come (callSourceConnectionStarted:); all285's
	 * answer never reached us. callservicesd's own FaceTime source is said next to ours, to compare.
	 */
	{
		id owner = [manager valueForKey:@"delegate"];
		id facetime = [owner respondsToSelector:sel_registerName("faceTimeCallSource")] ?
		    [owner valueForKey:@"faceTimeCallSource"] : nil;
		char ours[300];

		strlcpy(ours, trace_what(source), sizeof(ours));
		say("before: ours %s; FaceTime's %s", ours, trace_what(facetime));
		((void (*)(id, SEL, BOOL))objc_msgSend)(source, sel_registerName("setConnected:"), YES);
		say("now: ours %s", trace_what(source));
	}
	say("our call source \"com.apple.coretelephony\" is in callservicesd's manager (%s): sources now %s",
	    [manager callSourceWithIdentifier:@"com.apple.coretelephony"] == source ? "found again" : "NOT FOUND AGAIN",
	    [[[manager valueForKey:@"callSources"] valueForKey:@"identifier"] description].UTF8String);
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), 150 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(timer, ^{
		voice_poll();
	});
	dispatch_resume(timer);
	objc_setAssociatedObject(provider, "hk-timer", timer, OBJC_ASSOCIATION_RETAIN);
	/* (all292) iOS's picked route (speaker / earpiece), once a second during a call */
	dispatch_source_t route_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
	dispatch_source_set_timer(route_timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(route_timer, ^{
		@autoreleasepool {
			route_tick();
			identities(false);
		}
	});
	dispatch_resume(route_timer);
	objc_setAssociatedObject(provider, "hk-route-timer", route_timer, OBJC_ASSOCIATION_RETAIN);
}

static void speaker_notes(void);

/* callservicesd's CXCallSourceManager, caught as it is made (its delegate: CSDProviderCallDataSource) */
static IMP manager_init_was;

static id
manager_init(id self, SEL _cmd, id delegate, dispatch_queue_t q)
{
	id made = ((id (*)(id, SEL, id, dispatch_queue_t))manager_init_was)(self, _cmd, delegate, q);

	say("a call source manager is made (delegate %s)", delegate ? object_getClassName(delegate) : "none");
	if (made != nil && manager == nil) {
		manager = made;
		trace_install();
		rec_install();
		/* (all295 cleanup) route_watch() not any more: its CSDCallStateController pick and AVSystemController notes never fired */
		speaker_notes();
		/* (once callservicesd has set up the rest: its own sources are added right after) */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), q ? q : dispatch_get_main_queue(), ^{
			calls_start();
		});
	}
	return made;
}

/*
 * ---- the speaker button, in the in-call screen (12-11, all293) --------------------------------------------------------
 * all290-292: no pick ever reached callservicesd and iOS's audio system never named a picked route there. So the library
 * is also in InCallService (etc/inject.conf): the screen's TURouteController picks are logged with the routes it offers,
 * and a pick of the speaker / receiver is posted as a notification ("org.hakios.calls.speaker.1" / ".0") that callservicesd
 * turns into "S 1" / "S 0" for the kernel (a notification passes the in-call screen's sandbox; the device might not).
 */
#define SPEAKER_ON_NOTE  "org.hakios.calls.speaker.1"
#define SPEAKER_OFF_NOTE "org.hakios.calls.speaker.0"
static bool ics_speaker;        /* (the in-call screen: the loudspeaker is picked) */

static void
ics_route_text(id route, char *text, size_t size)
{
	BOOL speaker = [route respondsToSelector:sel_registerName("isSpeaker")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker"));
	BOOL receiver = [route respondsToSelector:sel_registerName("isReceiver")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isReceiver"));
	NSString *ident = [route respondsToSelector:sel_registerName("uniqueIdentifier")] ? [route valueForKey:@"uniqueIdentifier"] : nil;

	snprintf(text, size, "\"%s\"%s%s", ident ? ident.UTF8String : "?", speaker ? " SPEAKER" : "", receiver ? " RECEIVER" : "");
}

static void
ics_pick(id controller, id route, const char *how)
{
	char text[200];

	if (route == nil) {
		say("the screen picks %s: NO ROUTE", how);
		return;
	}
	ics_route_text(route, text, sizeof(text));
	say("the screen picks %s: %s", how, text);
	if ([route respondsToSelector:sel_registerName("isSpeaker")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker"))) {
		ics_speaker = true;
		notify_post(SPEAKER_ON_NOTE);
	} else if ([route respondsToSelector:sel_registerName("isReceiver")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isReceiver"))) {
		ics_speaker = false;
		notify_post(SPEAKER_OFF_NOTE);
	}
}

static void
ics_routes(id controller)
{
	static int told;
	NSMutableArray *names = [NSMutableArray array];

	if (told++ >= 12) {
		return;
	}
	@try {
		for (id route in [controller valueForKey:@"routes"]) {
			char text[200];

			ics_route_text(route, text, sizeof(text));
			[names addObject:@(text)];
		}
	} @catch (NSException *e) {
		[names addObject:@"(unreadable)"];
	}
	say("the screen's routes: %s", [[names componentsJoinedByString:@", "] UTF8String]);
}

static IMP ics_pick1_was, ics_pick2_was, ics_pick3_was, ics_pick4_was;

/*
 * (all294) all293 found it: the screen's TURouteController has NO routes ("Forcing speaker/audioRoute button to be selected=1
 * due to 0 audio routes" in InCallService): iOS's audio system offers none here, so the button shows on and does nothing.
 * When its list is empty, the screen is given two: "hakios.receiver" (the earpiece) and "hakios.speaker"; a pick of one of
 * them is ours (the state, the screen told through handleRoutesByUniqueIdentifierUpdated:, callservicesd -> the kernel).
 * Every call begins on the earpiece (callservicesd posts org.hakios.calls.idle between calls).
 */
#define CALLS_IDLE_NOTE "org.hakios.calls.idle"
static IMP ics_rbu_was, ics_routes_was, ics_picked_was, ics_spk_was, ics_rcv_was, ics_handle_was;
static __weak id ics_controller;

static id
ics_route(bool speaker)
{
	Class class = objc_getClass("TURoute");
	id route = [[class alloc] initWithUniqueIdentifier:speaker ? @"hakios.speaker" : @"hakios.receiver"
	    name:speaker ? @"Speaker" : @"iPhone"];

	((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName(speaker ? "setSpeaker:" : "setReceiver:"), YES);
	((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName("setCurrentlyPicked:"), speaker == ics_speaker);
	if (!speaker) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName("setDefaultRoute:"), YES);
	}
	return route;
}

/*
 * (all296) all295's first call: speaker on, then NOT back. audiomxd crashed right after the switch (FigUserCrashWithMessage,
 * CoreMedia +0x10c; also on calls10/11, never on all294's good call); once it was back, the screen's list was evidently no
 * longer empty, so all294/295 (ours only for an EMPTY list) gave the screen the real list -- no earpiece to go back to.
 * Now the screen ALWAYS has ours: real built-in speaker/receiver routes are replaced by ours, any other real route (Bluetooth,
 * AirPods, car, wired) is kept and then ours are not picked if it is. The real routes are said the first times they differ.
 */
static bool
ics_flag(id route, const char *what)
{
	SEL sel = sel_registerName(what);

	return [route respondsToSelector:sel] && ((BOOL (*)(id, SEL))objc_msgSend)(route, sel);
}

static bool
ics_builtin(id route)
{
	NSString *ident = [route respondsToSelector:sel_registerName("uniqueIdentifier")] ? [route valueForKey:@"uniqueIdentifier"] : nil;

	return ics_flag(route, "isSpeaker") || ics_flag(route, "isReceiver") ||
	    ([ident isKindOfClass:[NSString class]] && [ident hasPrefix:@"hakios."]);
}

static void
ics_tell_real(id real)
{
	static int told;
	static NSUInteger last_count = ~0ul;
	NSUInteger count = [real respondsToSelector:@selector(count)] ? [real count] : 0;
	NSMutableArray *names = [NSMutableArray array];

	if (count == last_count || told >= 8) {
		return;
	}
	last_count = count;
	told++;
	for (id route in ([real isKindOfClass:[NSDictionary class]] ? [real allValues] : real)) {
		char text[200];

		ics_route_text(route, text, sizeof(text));
		[names addObject:@(text)];
	}
	say("the screen's REAL routes now (%lu): %s", (unsigned long)count, [[names componentsJoinedByString:@", "] UTF8String]);
}

/* the real routes as a list: ours instead of the built-in ones; *other_picked = a kept (other) route is the picked one */
static NSArray *
ics_merged_list(id real, bool *other_picked)
{
	NSMutableArray *list = [NSMutableArray array];
	bool other = false;

	if (real != nil && [real respondsToSelector:@selector(count)] && [real count] != 0) {
		ics_tell_real(real);
		for (id route in ([real isKindOfClass:[NSDictionary class]] ? [real allValues] : real)) {
			if (ics_builtin(route)) {
				continue;
			}
			[list addObject:route];
			other = other || ics_flag(route, "isCurrentlyPicked");
		}
	}
	if (other_picked != NULL) {
		*other_picked = other;
	}
	return list;
}

static id
ics_route_picked(bool speaker, bool other_picked)
{
	id route = ics_route(speaker);

	if (other_picked) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName("setCurrentlyPicked:"), NO);
	}
	return route;
}

static NSArray *
ics_merge_array(id real)
{
	bool other;
	NSMutableArray *list = [ics_merged_list(real, &other) mutableCopy];

	[list insertObject:ics_route_picked(true, other) atIndex:0];
	[list insertObject:ics_route_picked(false, other) atIndex:0];
	return list;
}

static NSDictionary *
ics_merge_dict(id real)
{
	bool other;
	NSMutableDictionary *dict = [NSMutableDictionary dictionary];

	for (id route in ics_merged_list(real, &other)) {
		id ident = [route valueForKey:@"uniqueIdentifier"];

		if (ident != nil) {
			dict[ident] = route;
		}
	}
	dict[@"hakios.receiver"] = ics_route_picked(false, other);
	dict[@"hakios.speaker"] = ics_route_picked(true, other);
	return dict;
}

static id
ics_rbu_fn(id self, SEL _cmd)
{
	id real = ((id (*)(id, SEL))ics_rbu_was)(self, _cmd);

	ics_controller = self;
	return ics_merge_dict(real);
}

static id
ics_routes_fn(id self, SEL _cmd)
{
	id real = ((id (*)(id, SEL))ics_routes_was)(self, _cmd);

	ics_controller = self;
	return ics_merge_array(real);
}

static id
ics_picked_fn(id self, SEL _cmd)
{
	id real = ((id (*)(id, SEL))ics_picked_was)(self, _cmd);

	/* a picked Bluetooth/car/wired route stays; a real built-in one (or none) = ours */
	return real != nil && !ics_builtin(real) ? real : ics_route(ics_speaker);
}

static id
ics_spk_fn(id self, SEL _cmd)
{
	(void)((id (*)(id, SEL))ics_spk_was)(self, _cmd);
	return ics_route(true);
}

static id
ics_rcv_fn(id self, SEL _cmd)
{
	(void)((id (*)(id, SEL))ics_rcv_was)(self, _cmd);
	return ics_route(false);
}

static void
ics_handle_fn(id self, SEL _cmd, id updated)
{
	ics_controller = self;
	((void (*)(id, SEL, id))ics_handle_was)(self, _cmd, ics_merge_dict(updated));
}

/* a pick of one of our two routes: true when it was ours (the real pick is then not made: callservicesd has no such route) */
static bool
ics_pick_ours(id controller, id route)
{
	NSString *ident = [route respondsToSelector:sel_registerName("uniqueIdentifier")] ? [route valueForKey:@"uniqueIdentifier"] : nil;

	if (![ident isKindOfClass:[NSString class]] || ![ident hasPrefix:@"hakios."]) {
		return false;
	}
	ics_speaker = [ident isEqualToString:@"hakios.speaker"];
	say("the screen picks OUR route %s", ics_speaker ? "THE LOUDSPEAKER" : "the earpiece");
	notify_post(ics_speaker ? SPEAKER_ON_NOTE : SPEAKER_OFF_NOTE);
	if (ics_handle_was != NULL) {
		id real = ics_rbu_was != NULL ? ((id (*)(id, SEL))ics_rbu_was)(controller, sel_registerName("routesByUniqueIdentifier")) : nil;

		((void (*)(id, SEL, id))ics_handle_was)(controller, sel_registerName("handleRoutesByUniqueIdentifierUpdated:"),
		    ics_merge_dict(real));
	}
	return true;
}

static void
ics_pick1_fn(id self, SEL _cmd, id route)
{
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRoute:");
	((void (*)(id, SEL, id))ics_pick1_was)(self, _cmd, route);
}

static void
ics_pick2_fn(id self, SEL _cmd, id route, long long provenance)
{
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRoute:routeSelectionProvenance:");
	((void (*)(id, SEL, id, long long))ics_pick2_was)(self, _cmd, route, provenance);
}

static void
ics_pick3_fn(id self, SEL _cmd, id identifier)
{
	id route = nil;

	@try {
		route = [[self valueForKey:@"routesByUniqueIdentifier"] objectForKey:identifier];
	} @catch (NSException *e) {
	}
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRouteWithUniqueIdentifier:");
	((void (*)(id, SEL, id))ics_pick3_was)(self, _cmd, identifier);
}

static void
ics_pick4_fn(id self, SEL _cmd, id identifier, long long provenance)
{
	id route = nil;

	@try {
		route = [[self valueForKey:@"routesByUniqueIdentifier"] objectForKey:identifier];
	} @catch (NSException *e) {
	}
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRouteWithUniqueIdentifier:routeSelectionProvenance:");
	((void (*)(id, SEL, id, long long))ics_pick4_was)(self, _cmd, identifier, provenance);
}

static void
ics_init(void)
{
	Class class = objc_getClass("TURouteController");
	struct {
		const char *sel;
		IMP fn;
		IMP *was;
	} hooks[] = {
		{ "pickRoute:", (IMP)ics_pick1_fn, &ics_pick1_was },
		{ "pickRoute:routeSelectionProvenance:", (IMP)ics_pick2_fn, &ics_pick2_was },
		{ "pickRouteWithUniqueIdentifier:", (IMP)ics_pick3_fn, &ics_pick3_was },
		{ "pickRouteWithUniqueIdentifier:routeSelectionProvenance:", (IMP)ics_pick4_fn, &ics_pick4_was },
	};
	unsigned done = 0;

	for (unsigned i = 0; class != Nil && i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		Method m = class_getInstanceMethod(class, sel_registerName(hooks[i].sel));

		if (m != NULL) {
			*hooks[i].was = method_setImplementation(m, hooks[i].fn);
			done++;
		}
	}
	say("in the in-call screen: %u of 4 TURouteController picks watched", done);
	{
		struct {
			const char *sel;
			IMP fn;
			IMP *was;
		} lists[] = {
			{ "routesByUniqueIdentifier", (IMP)ics_rbu_fn, &ics_rbu_was },
			{ "routes", (IMP)ics_routes_fn, &ics_routes_was },
			{ "pickedRoute", (IMP)ics_picked_fn, &ics_picked_was },
			{ "speakerRoute", (IMP)ics_spk_fn, &ics_spk_was },
			{ "receiverRoute", (IMP)ics_rcv_fn, &ics_rcv_was },
			{ "handleRoutesByUniqueIdentifierUpdated:", (IMP)ics_handle_fn, &ics_handle_was },
		};
		unsigned got = 0;

		for (unsigned i = 0; class != Nil && i < sizeof(lists) / sizeof(lists[0]); i++) {
			Method m = class_getInstanceMethod(class, sel_registerName(lists[i].sel));

			if (m != NULL) {
				*lists[i].was = method_setImplementation(m, lists[i].fn);
				got++;
			}
		}
		/* ics_picked_fn needs the real list: without it, no own routes at all */
		if (ics_rbu_was == NULL) {
			say("in the in-call screen: no routesByUniqueIdentifier: no own routes");
		}
		say("in the in-call screen: %u of 6 route list methods given our earpiece + speaker when empty", got);
	}
	{
		int token;

		notify_register_dispatch(CALLS_IDLE_NOTE, &token, dispatch_get_main_queue(), ^(int t) {
			id controller = ics_controller;

			if (!ics_speaker) {
				return;
			}
			ics_speaker = false;        /* (the next call begins on the earpiece, as the kernel's) */
			if (controller != nil && ics_handle_was != NULL && ics_rbu_was != NULL) {
				id real = ((id (*)(id, SEL))ics_rbu_was)(controller, sel_registerName("routesByUniqueIdentifier"));

				((void (*)(id, SEL, id))ics_handle_was)(controller, sel_registerName("handleRoutesByUniqueIdentifierUpdated:"),
				    ics_merge_dict(real));
			}
		});
	}
}

/* (callservicesd) the in-call screen's speaker picks, for the kernel */
static void
speaker_notes(void)
{
	int token;

	notify_register_dispatch(SPEAKER_ON_NOTE, &token, queue, ^(int t) {
		say("the in-call screen picked THE LOUDSPEAKER");
		route_last = 1;
		voice_write("S 1");
	});
	notify_register_dispatch(SPEAKER_OFF_NOTE, &token, queue, ^(int t) {
		say("the in-call screen picked the receiver");
		route_last = 0;
		voice_write("S 0");
	});
}

static bool calls_ids_unblock_done;
static unsigned calls_ids_unblock_said;

static void
calls_ids_unblock_try(void)
{
	Class cls;
	SEL sel;
	Method method;
	const char *types;

	if (calls_ids_unblock_done) {
		return;
	}
	cls = objc_getClass("IDSDaemonController");
	if (cls == Nil) {
		return;
	}
	sel = sel_registerName("blockUntilConnected");
	method = class_getInstanceMethod(cls, sel);
	types = method ? method_getTypeEncoding(method) : NULL;
	if (method == NULL || types == NULL || types[0] != 'v') {
		return;
	}
	calls_ids_unblock_done = true;
	void (^nonblocking)(id) = ^void (__unused id self) {
		if (calls_ids_unblock_said++ < 4) {
			say("ids-unblock: skipped blocking -[IDSDaemonController blockUntilConnected]");
		}
	};
	method_setImplementation(method, imp_implementationWithBlock(nonblocking));
	say("ids-unblock: hooked -[IDSDaemonController blockUntilConnected] (%s)", types);
}

static void
calls_image_added(__unused const struct mach_header *mh, __unused intptr_t slide)
{
	if (!calls_ids_unblock_done) {
		calls_ids_unblock_try();
	}
}

__attribute__((constructor)) static void
calls_init(void)
{
	Class class;
	Method m;

	if (strcmp(getprogname(), "InCallService") == 0) {
		ics_init();
		return;
	}

	if (strcmp(getprogname(), "callservicesd") != 0) {
		return;
	}
	calls_ids_unblock_try();
	_dyld_register_func_for_add_image(calls_image_added);
	queue = dispatch_queue_create("hakios.calls", DISPATCH_QUEUE_SERIAL);
	class = objc_getClass("CXCallSourceManager");
	m = class ? class_getInstanceMethod(class, sel_registerName("initWithDelegate:queue:")) : NULL;
	if (m == NULL) {
		say("no -[CXCallSourceManager initWithDelegate:queue:]: nothing done");
		return;
	}
	manager_init_was = method_setImplementation(m, (IMP)manager_init);
	say("loaded: waiting for callservicesd's call source manager");
}
