/*
 * Both SIMs, as iOS's own apps and daemons know them (2026-12-22, boot-arg dual_sim=1 and a card in each slot).
 *
 * They ask CoreTelephony for the subscriptions, whose CommCenter is not here. With two SIMs in use the questions are answered in
 * the process itself (sims_answer()); with one all is as before. Used by components/sms/inject_sms.m (imagent, MobileSMS),
 * components/calls/inject_calls.m (callservicesd) and components/cellular/inject_sims.m (the other ones); Settings and Control
 * Center have components/cellular/cellular.m.
 *
 * A line is known by its context's UUID (CoreTelephony's own for a slot). Its label's id, "SIM ID" in Messages, is the same UUID in
 * text: Messages looks a line's short name up among the Phone provider's sender identities by it.
 *
 * Before including it: say(const char *, ...), and SIMS_VOICE, the choice told as "the default line". ARC.
 */
#pragma once

#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <sys/sysctl.h>

#ifndef SIMS_VOICE
#define SIMS_VOICE      "kern.hakios.cellular_voice_line"
#endif
#define SIMS_LINES_PATH @"/var/mobile/Library/Preferences/com.ioshyper.cellular-lines.plist"    /* (written by cellular.m) */

static int
sims_int(const char *name)
{
	int value = 0;
	size_t size = sizeof(value);

	return sysctlbyname(name, &value, &size, NULL, 0) == 0 ? value : 0;
}

/* nil: empty, or not for this process */
static NSString *
sims_string(const char *name)
{
	char text[128] = "";
	size_t size = sizeof(text) - 1;

	return sysctlbyname(name, text, &size, NULL, 0) == 0 && text[0] != 0 ? [NSString stringWithUTF8String:text] : nil;
}

static BOOL
two_sims(void)
{
	return sims_int("kern.hakios.cellular_lines") > 1;
}

static NSString *
sim_number(int line)
{
	return sims_string(line ? "kern.hakios.cellular2_number" : "kern.hakios.cellular_number");
}

static id
sim_context(int line)
{
	static id contexts[2];
	Class cls = objc_getClass("CTXPCServiceSubscriptionContext");
	SEL with_slot = sel_registerName("contextWithSlot:");

	@synchronized ([NSUUID class]) {
		if (contexts[line] == nil && [cls respondsToSelector:with_slot]) {
			contexts[line] = ((id (*)(id, SEL, long))objc_msgSend)(cls, with_slot, line + 1);
		}
		return contexts[line];
	}
}

/* nil: CoreTelephony is not in this process */
static NSUUID *
sim_uuid(int line)
{
	id context = sim_context(line);
	SEL sel = sel_registerName("uuid");
	id uuid = [context respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(context, sel) : nil;

	return [uuid isKindOfClass:[NSUUID class]] ? uuid : nil;
}

/* the line's name: as given in Settings, else Apple's for that slot */
static NSString *
sim_name(int line)
{
	NSDictionary *labels = [NSDictionary dictionaryWithContentsOfFile:SIMS_LINES_PATH][@"labels"];
	id kept = [labels isKindOfClass:[NSDictionary class]] ? labels[line ? @"1" : @"0"] : nil;
	id name = [kept isKindOfClass:[NSDictionary class]] ? kept[@"label"] : nil;

	if ([name isKindOfClass:[NSString class]] && [name length] > 0) return name;
	if ([[NSLocale preferredLanguages].firstObject hasPrefix:@"zh"]) return line ? @"副号" : @"主号";
	return line ? @"Secondary" : @"Primary";
}

/* all of it in one text: another text, and iOS is to be told again */
static NSString *
sims_now(void)
{
	return !two_sims() ? @"one" : [NSString stringWithFormat:@"%d %d %@ %@ %@ %@", sims_int("kern.hakios.cellular_data_line"),
	    sims_int(SIMS_VOICE), sim_name(0), sim_name(1), sim_number(0), sim_number(1)];
}

static void
sims_put(id object, NSString *key, id value)
{
	@try {
		[object setValue:value forKey:key];
	} @catch (NSException *e) {
		say("two SIMs: %s of %s: %s", key.UTF8String, object_getClassName(object), e.name.UTF8String);
	}
}

static id sims_info, sims_active;       /* CTXPCServiceSubscriptionInfo, CTXPCContexts */

/* NO with one SIM: the question goes where it went before */
static BOOL
sims_made(void)
{
	static NSString *made;
	NSString *now = sims_now();
	Class info = objc_getClass("CTXPCServiceSubscriptionInfo"), active = objc_getClass("CTXPCContexts"), one = objc_getClass("CTXPCContextInfo");
	SEL init3 = sel_registerName("initWithUUID:andAccountID:andSlot:");

	if ([now isEqualToString:@"one"] || info == Nil || sim_uuid(0) == nil || sim_uuid(1) == nil) return NO;
	@synchronized ([NSUUID class]) {
		int data = sims_int("kern.hakios.cellular_data_line") == 1, voice = sims_int(SIMS_VOICE) == 1;
		NSArray *both = @[ sim_context(0), sim_context(1) ];
		NSMutableArray *lines = [NSMutableArray array];

		if (sims_info != nil && [now isEqualToString:made]) return YES;
		for (int line = 0; line < 2; line++) {
			NSString *number = sim_number(line);

			sims_put(both[line], @"isSimPresent", @YES);
			sims_put(both[line], @"isSimGood", @YES);
			sims_put(both[line], @"labelID", sim_uuid(line).UUIDString);
			sims_put(both[line], @"label", sim_name(line));
			if (number != nil) sims_put(both[line], @"phoneNumber", number);
			sims_put(both[line], @"userDataPreferred", @(line == data));
			sims_put(both[line], @"userDefaultVoice", @(line == voice));
			if ([one instancesRespondToSelector:init3]) {
				id l = ((id (*)(id, SEL, id, id, long))objc_msgSend)([one alloc], init3, sim_uuid(line),
				    [NSString stringWithFormat:@"hakios-sim-%d", line + 1], line + 1);

				sims_put(l, @"labelID", sim_uuid(line).UUIDString);
				sims_put(l, @"label", sim_name(line));
				if (l != nil) [lines addObject:l];
			}
		}
		id fresh = [[info alloc] init];

		for (NSString *key in @[ @"subscriptions", @"subscriptionsInUse", @"subscriptionsValid" ]) sims_put(fresh, key, both);
		if (active != Nil && lines.count == 2) {
			id contexts = [[active alloc] init];

			sims_put(contexts, @"subscriptions", lines);
			sims_put(contexts, @"existingUserSubscriptions", lines);
			sims_put(contexts, @"voicePreferred", sim_uuid(voice));
			sims_put(contexts, @"dataPreferred", sim_uuid(data));
			sims_active = contexts;
		}
		sims_info = fresh;
		made = now;
	}
	return YES;
}

/* one question of CoreTelephonyClient's of the kind "- (id)NAME:(NSError **)error" answered with what ANSWER gives, if anything */
static BOOL
sims_hook(const char *name, id (^answer)(void))
{
	Class client = objc_getClass("CoreTelephonyClient");
	SEL sel = sel_registerName(name);
	Method m = class_getInstanceMethod(client, sel);
	const char *type = m != NULL ? method_getTypeEncoding(m) : "";
	id (*was)(id, SEL, NSError *__autoreleasing *);

	if (strncmp(type, "@24@0:8^@16", 11) != 0) {
		say("two SIMs: -[CoreTelephonyClient %s] is not as expected (%s): not answered", name, m != NULL ? type : "missing");
		return NO;
	}
	was = (id (*)(id, SEL, NSError *__autoreleasing *))method_getImplementation(m);
	method_setImplementation(m, imp_implementationWithBlock(^id(id self, NSError *__autoreleasing *error) {
		id ours = sims_made() ? answer() : nil;

		if (ours == nil) return was(self, sel, error);
		if (error != NULL) *error = nil;
		return ours;
	}));
	return YES;
}

/* the questions answered in this process from here on */
static BOOL
sims_answer(void)
{
	BOOL info = sims_hook("getSubscriptionInfoWithError:", ^{ return sims_info; });

	sims_hook("getActiveContexts:", ^{ return sims_active; });
	sims_hook("getPreferredDataSubscriptionContextSync:", ^{ return sim_context(sims_int("kern.hakios.cellular_data_line") == 1); });
	sims_hook("getUserDefaultVoiceSubscriptionContext:", ^{ return sim_context(sims_int(SIMS_VOICE) == 1); });
	return info;
}
