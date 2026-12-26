/*
 * inject_sirittsd.m: /hakios/lib/libhakios-sirittsd.dylib, injected into sirittsd (etc/inject.conf). Siri's spoken answers:
 *  - Apple's online voices are not asked (they need a device certificate);
 *  - a request with an audio session that is gone gets a valid one.
 * The voices themselves (TextToSpeechMauiSupport: common, en-US Samantha, zh-CN) are in the system image
 * (darwin/tools/select-system.py).
 */

#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdint.h>

typedef void (*MSHookFunction_t)(void *symbol, void *replace, void **result);

/* Apple's online voices want a device certificate this phone has not got, and the try costs 5 to 15 s: the voice in the
 * system image speaks at once instead */
static uint8_t (*orig_disableServerTTS)(void *self) = NULL;
static uint8_t my_disableServerTTS(void *self) {
    (void)self;
    return 1; /* Swift Optional<Bool>.some(true) */
}

/* a request whose audio session is gone gets this process's own: else "sessionID not valid" and no sound */
static id (*orig_retrieveSession)(id, SEL, unsigned int) = NULL;
static id my_retrieveSession(id self, SEL _cmd, unsigned int sid) {
    id s = orig_retrieveSession ? orig_retrieveSession(self, _cmd, sid) : nil;
    if (!s && sid != 0) {
        return [AVAudioSession sharedInstance];
    }
    return s;
}

static unsigned int (*orig_audioSessionId)(id, SEL) = NULL;
static unsigned int my_audioSessionId(id self, SEL _cmd) {
    unsigned int sid = orig_audioSessionId ? orig_audioSessionId(self, _cmd) : 0;
    if (sid != 0 && orig_retrieveSession) {
        id s = orig_retrieveSession([AVAudioSession class], sel_registerName("retrieveSessionWithID:"), sid);
        if (!s) {
            return ((unsigned int (*)(id, SEL))objc_msgSend)([AVAudioSession sharedInstance],
                                                             sel_registerName("opaqueSessionID"));
        }
    }
    return sid;
}

__attribute__((constructor))
static void hakios_sirittsd_init(void) {
    void *sub = dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_NOW);
    if (!sub) sub = dlopen("/var/jb/Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate", RTLD_NOW);
    MSHookFunction_t hook = sub ? (MSHookFunction_t)dlsym(sub, "MSHookFunction") : NULL;

    if (hook) {
        void *fw = dlopen("/System/Library/PrivateFrameworks/SiriTTSService.framework/SiriTTSService", RTLD_NOW);
        void *sym = dlsym(fw ? fw : RTLD_DEFAULT, "$s14SiriTTSService16InternalSettingsC16disableServerTTSSbSgvgTj");
        if (!sym) sym = dlsym(fw ? fw : RTLD_DEFAULT, "$s14SiriTTSService16InternalSettingsC16disableServerTTSSbSgvg");
        if (sym) {
            hook(sym, (void *)my_disableServerTTS, (void **)&orig_disableServerTTS);
        }
    }
    Class avs = objc_getClass("AVAudioSession");
    if (avs) {
        Method ms = class_getClassMethod(avs, sel_registerName("retrieveSessionWithID:"));
        if (ms) orig_retrieveSession = (id(*)(id, SEL, unsigned int))method_setImplementation(ms, (IMP)my_retrieveSession);
    }
    Class req = objc_getClass("SiriTTSSpeechRequest");
    if (req) {
        Method mr = class_getInstanceMethod(req, sel_registerName("audioSessionId"));
        if (!mr) mr = class_getInstanceMethod(req, sel_registerName("audioSessionID"));
        if (mr) orig_audioSessionId = (unsigned int(*)(id, SEL))method_setImplementation(mr, (IMP)my_audioSessionId);
    }
}
