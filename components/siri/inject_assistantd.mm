/*
 * inject_assistantd.mm: /hakios/lib/libhakios-assistantd.dylib, injected into assistantd (etc/inject.conf).
 *
 * 1. FairPlay Mach guard (from inject_assistantd.c):
 *    fairplayd does not run here, so any lookup/message to com.apple.fairplayd* fails immediately with
 *    MACH_SEND_INVALID_DEST, and blocking MIG 1200-1299 calls from assistantd get a 5 s timeout so
 *    ADCommandCenterQueue never deadlocks.
 *
 * 2. Siri & Dictation SAP v200 session authentication:
 *    Hooks ADDeviceAuthenticationSessionV1 and ADDeviceAuthenticationSessionV0 in assistantd and backs
 *    them with apple_auth::SapSession (SAP 200) so ADSessionRemoteServer can complete the guzzoni.apple.com
 *    certificate -> handshake -> validationData flow without fairplayd.
 *    Per iOS 27 (24A437) disassembly of -[ADDeviceAuthenticationSessionV1 signData:error:], V1 ignores the
 *    input NSData and signs an empty 0-byte buffer; V0 signs the passed NSData directly.
 */
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <apple_auth/core.hpp>
#include <CommonCrypto/CommonDigest.h>
#include <uuid/uuid.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <memory>
#include <mutex>
#include <unordered_map>

/* <servers/bootstrap.h> is not in our SDK; libxpc exports it */
extern "C" kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);
extern "C" CFStringRef IDSCopyLocalDeviceUniqueID(void);

#define FP_PREFIX       "com.apple.fairplayd"
#define FP_PORTS        8
#define MIG_LOW         1200
#define MIG_HIGH        1299
#define WAIT_MS         5000

static int console_fd = -1;
static _Atomic mach_port_t fp_ports[FP_PORTS];
static uintptr_t main_lo, main_hi;

static void
say(const char *format, ...)
{
	char line[320];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (console_fd >= 0) {
		(void)write(console_fd, line, strlen(line));
		return;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, strlen(line));
		close(fd);
	}
}

static bool
told_enough(_Atomic unsigned *count)
{
	unsigned n = atomic_fetch_add(count, 1);

	return n >= 20 && n % 100 != 0;
}

static bool
is_fp_port(mach_port_t port)
{
	if (port == MACH_PORT_NULL) {
		return false;
	}
	for (int i = 0; i < FP_PORTS; i++) {
		if (atomic_load(&fp_ports[i]) == port) {
			return true;
		}
	}
	return false;
}

static void
remember_fp_port(mach_port_t port)
{
	for (int i = 0; i < FP_PORTS; i++) {
		mach_port_t expected = MACH_PORT_NULL;

		if (atomic_load(&fp_ports[i]) == port ||
		    atomic_compare_exchange_strong(&fp_ports[i], &expected, port)) {
			return;
		}
	}
}

static kern_return_t
hk_bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *port)
{
	kern_return_t kr = bootstrap_look_up(bp, name, port);

	if (kr == KERN_SUCCESS && port != NULL && name != NULL && strncmp(name, FP_PREFIX, strlen(FP_PREFIX)) == 0) {
		remember_fp_port(*port);
		say("assistantd: %s looked up (port 0x%x): its messages will fail at once, fairplayd does not run here\n",
		    name, *port);
	}
	return kr;
}

static mach_msg_return_t
hk_mach_msg(mach_msg_header_t *msg, mach_msg_option_t option, mach_msg_size_t send_size, mach_msg_size_t rcv_size,
    mach_port_name_t rcv_name, mach_msg_timeout_t timeout, mach_port_name_t notify)
{
	static _Atomic unsigned told_fp, told_wait;
	uintptr_t caller = (uintptr_t)__builtin_return_address(0);

	if ((option & MACH_SEND_MSG) && msg != NULL) {
		mach_port_t remote = msg->msgh_remote_port;
		mach_msg_id_t id = msg->msgh_id;

		if (is_fp_port(remote)) {
			if (!told_enough(&told_fp)) {
				say("assistantd: message %d to fairplayd (port 0x%x) fails at once: MACH_SEND_INVALID_DEST\n",
				    id, remote);
			}
			return MACH_SEND_INVALID_DEST;
		}
		if ((option & MACH_RCV_MSG) && !(option & (MACH_RCV_TIMEOUT | MACH_SEND_TIMEOUT)) &&
		    id >= MIG_LOW && id <= MIG_HIGH && caller >= main_lo && caller < main_hi) {
			mach_msg_return_t mr = mach_msg(msg, option | MACH_SEND_TIMEOUT | MACH_RCV_TIMEOUT, send_size, rcv_size,
			    rcv_name, WAIT_MS, notify);

			if (mr == MACH_RCV_TIMED_OUT || mr == MACH_SEND_TIMED_OUT) {
				if (!told_enough(&told_wait)) {
					say("assistantd: message %d (port 0x%x, from assistantd+0x%lx) had no reply in %d ms: 0x%x\n",
					    id, remote, (unsigned long)(caller - main_lo), WAIT_MS, mr);
				}
			}
			return mr;
		}
	}
	return mach_msg(msg, option, send_size, rcv_size, rcv_name, timeout, notify);
}

static CFStringRef
hk_IDSCopyLocalDeviceUniqueID(void)
{
	/* one id per phone, always the same on it: a UUID made from the hash of the phone's own UniqueDeviceID (never
	 * that id itself); a random one for this run when MobileGestalt gives none */
	static CFStringRef cached;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		CFStringRef (*answer)(CFStringRef) = (CFStringRef (*)(CFStringRef))dlsym(
		    dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY), "MGCopyAnswer");
		NSString *udid = answer != NULL ? (__bridge_transfer NSString *)answer(CFSTR("UniqueDeviceID")) : nil;
		uuid_t u;

		if ([udid isKindOfClass:NSString.class] && udid.length > 0) {
			NSData *d = [[@"ios-hyper.siri.ids:" stringByAppendingString:udid] dataUsingEncoding:NSUTF8StringEncoding];
			unsigned char h[CC_SHA256_DIGEST_LENGTH];

			CC_SHA256(d.bytes, (CC_LONG)d.length, h);
			memcpy(u, h, sizeof(u));
			u[6] = (u[6] & 0x0f) | 0x50;
			u[8] = (u[8] & 0x3f) | 0x80;
		} else {
			uuid_generate_random(u);
		}
		cached = (CFStringRef)CFBridgingRetain([[NSUUID alloc] initWithUUIDBytes:u].UUIDString);
	});
	return CFStringCreateCopy(kCFAllocatorDefault, cached);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement;
	const void *original;
} interposers[] = {
	{ (const void *)hk_bootstrap_look_up, (const void *)bootstrap_look_up },
	{ (const void *)hk_mach_msg, (const void *)mach_msg },
	{ (const void *)hk_IDSCopyLocalDeviceUniqueID, (const void *)IDSCopyLocalDeviceUniqueID },
};

/* ---- SAP v200 authentication hooks for ADDeviceAuthenticationSessionV1 / V0 ---- */

struct SiriSapCtx {
	std::unique_ptr<apple_auth::SapSession> sap;
	NSUInteger state = 0; /* 0=initial, 1=handshaking, 2=ready */
	bool is_v1 = true;
};

static std::mutex g_sap_mu;
static std::unordered_map<const void *, std::unique_ptr<SiriSapCtx>> g_sap_sessions;
static IMP g_v1_dealloc_orig = NULL;
static IMP g_v0_dealloc_orig = NULL;

static SiriSapCtx *
sap_ctx_get_locked(id self, bool is_v1, bool create)
{
	auto it = g_sap_sessions.find((__bridge const void *)self);
	if (it != g_sap_sessions.end()) {
		return it->second.get();
	}
	if (!create) {
		return nullptr;
	}
	auto ctx = std::make_unique<SiriSapCtx>();
	ctx->is_v1 = is_v1;
	SiriSapCtx *raw = ctx.get();
	g_sap_sessions[(__bridge const void *)self] = std::move(ctx);
	return raw;
}

static void
sap_ctx_erase(const void *self)
{
	std::lock_guard<std::mutex> lk(g_sap_mu);
	g_sap_sessions.erase(self);
}

static NSError *
sap_make_error(NSInteger code, const char *msg)
{
	NSString *desc = msg ? [NSString stringWithUTF8String:msg] : @"SAP authentication error";
	return [NSError errorWithDomain:@"com.apple.siri.auth"
	                           code:code
	                       userInfo:@{ NSLocalizedDescriptionKey: desc ?: @"SAP error" }];
}

static id
hk_v1_init(id self, SEL _cmd)
{
	struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
	id obj = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
	if (obj != nil) {
		std::lock_guard<std::mutex> lk(g_sap_mu);
		SiriSapCtx *ctx = sap_ctx_get_locked(obj, true, true);
		ctx->sap.reset();
		ctx->state = 0;
	}
	return obj;
}

static void
hk_v1_invalidate(id self, SEL _cmd)
{
	(void)_cmd;
	std::lock_guard<std::mutex> lk(g_sap_mu);
	SiriSapCtx *ctx = sap_ctx_get_locked(self, true, false);
	if (ctx) {
		ctx->sap.reset();
		ctx->state = 0;
	}
}

static void
hk_v0_invalidate(id self, SEL _cmd)
{
	(void)_cmd;
	std::lock_guard<std::mutex> lk(g_sap_mu);
	SiriSapCtx *ctx = sap_ctx_get_locked(self, false, false);
	if (ctx) {
		ctx->sap.reset();
		ctx->state = 0;
	}
}

/* self is a plain pointer in the two dealloc hooks: as an id, ARC keeps a reference over the original dealloc and
 * releases it afterwards, on freed memory, and assistantd dies (2026-12-25, three times in one run) */
static void
hk_v1_dealloc(void *self, SEL _cmd)
{
	sap_ctx_erase(self);
	if (g_v1_dealloc_orig != NULL) {
		((void (*)(void *, SEL))g_v1_dealloc_orig)(self, _cmd);
	}
}

static void
hk_v0_dealloc(void *self, SEL _cmd)
{
	sap_ctx_erase(self);
	if (g_v0_dealloc_orig != NULL) {
		((void (*)(void *, SEL))g_v0_dealloc_orig)(self, _cmd);
	}
}

static NSUInteger
hk_v1_sessionState(id self, SEL _cmd)
{
	(void)_cmd;
	std::lock_guard<std::mutex> lk(g_sap_mu);
	SiriSapCtx *ctx = sap_ctx_get_locked(self, true, false);
	return ctx ? ctx->state : 0;
}

static NSUInteger
hk_v0_sessionState(id self, SEL _cmd)
{
	(void)_cmd;
	std::lock_guard<std::mutex> lk(g_sap_mu);
	SiriSapCtx *ctx = sap_ctx_get_locked(self, false, false);
	return ctx ? ctx->state : 0;
}

static NSData *
sap_handshake_common(id self, bool is_v1, NSData *certData, NSError **error)
{
	if (certData == nil || [certData length] == 0) {
		if (error) {
			*error = sap_make_error(-1, "Empty certificate data");
		}
		return nil;
	}
	const uint8_t *bytes = static_cast<const uint8_t *>([certData bytes]);
	size_t len = static_cast<size_t>([certData length]);
	try {
		auto session = std::make_unique<apple_auth::SapSession>(apple_auth::ByteView(bytes, len));
		auto req = session->request();
		NSData *out = [NSData dataWithBytes:req.data() length:req.size()];
		{
			std::lock_guard<std::mutex> lk(g_sap_mu);
			SiriSapCtx *ctx = sap_ctx_get_locked(self, is_v1, true);
			ctx->sap = std::move(session);
			ctx->state = 1;
		}
		if (error) {
			*error = nil;
		}
		say("assistantd: SAP v%d handshake request ready (%zu bytes from %zu-byte cert)\n",
		    is_v1 ? 1 : 0, req.size(), len);
		return out;
	} catch (const std::exception &e) {
		say("assistantd: SAP v%d handshake request failed (cert %zu bytes): %s\n",
		    is_v1 ? 1 : 0, len, e.what());
		if (error) {
			*error = sap_make_error(-2, e.what());
		}
		return nil;
	}
}

static NSData *
hk_v1_handshake(id self, SEL _cmd, NSData *certData, NSError **error)
{
	(void)_cmd;
	return sap_handshake_common(self, true, certData, error);
}

static NSData *
hk_v0_handshake(id self, SEL _cmd, NSData *certData, NSError **error)
{
	(void)_cmd;
	return sap_handshake_common(self, false, certData, error);
}

static BOOL
sap_complete_common(id self, bool is_v1, NSData *respData, NSError **error)
{
	if (respData == nil || [respData length] == 0) {
		if (error) {
			*error = sap_make_error(-3, "Empty handshake response");
		}
		return NO;
	}
	const uint8_t *bytes = static_cast<const uint8_t *>([respData bytes]);
	size_t len = static_cast<size_t>([respData length]);
	std::lock_guard<std::mutex> lk(g_sap_mu);
	SiriSapCtx *ctx = sap_ctx_get_locked(self, is_v1, false);
	if (!ctx || !ctx->sap) {
		if (error) {
			*error = sap_make_error(-4, "SAP session not started");
		}
		return NO;
	}
	try {
		ctx->sap->finish(apple_auth::ByteView(bytes, len));
		ctx->state = 2;
		if (error) {
			*error = nil;
		}
		say("assistantd: SAP v%d handshake complete (reply %zu bytes)\n", is_v1 ? 1 : 0, len);
		return YES;
	} catch (const std::exception &e) {
		ctx->sap.reset();
		ctx->state = 0;
		say("assistantd: SAP v%d handshake finish failed (reply %zu bytes): %s\n",
		    is_v1 ? 1 : 0, len, e.what());
		if (error) {
			*error = sap_make_error(-5, e.what());
		}
		return NO;
	}
}

static BOOL
hk_v1_complete(id self, SEL _cmd, NSData *respData, NSError **error)
{
	(void)_cmd;
	return sap_complete_common(self, true, respData, error);
}

static BOOL
hk_v0_complete(id self, SEL _cmd, NSData *respData, NSError **error)
{
	(void)_cmd;
	return sap_complete_common(self, false, respData, error);
}

static NSData *
sap_sign_common(id self, bool is_v1, NSData *data, NSError **error)
{
	static _Atomic unsigned told_sign;
	std::lock_guard<std::mutex> lk(g_sap_mu);
	SiriSapCtx *ctx = sap_ctx_get_locked(self, is_v1, false);
	if (!ctx || !ctx->sap || !ctx->sap->ready()) {
		if (error) {
			*error = sap_make_error(-6, "SAP session not ready");
		}
		return nil;
	}
	try {
		apple_auth::Bytes sig;
		if (is_v1) {
			/* Per iOS 27 (24A437) V1 disassembly, V1 signs an empty buffer regardless of input data. */
			sig = ctx->sap->sign(apple_auth::ByteView{});
		} else if (data != nil && [data length] > 0) {
			const uint8_t *bytes = static_cast<const uint8_t *>([data bytes]);
			sig = ctx->sap->sign(apple_auth::ByteView(bytes, static_cast<size_t>([data length])));
		} else {
			sig = ctx->sap->sign(apple_auth::ByteView{});
		}
		if (error) {
			*error = nil;
		}
		if (!told_enough(&told_sign)) {
			say("assistantd: SAP v%d signed (%zu-byte input -> %zu-byte sig)\n",
			    is_v1 ? 1 : 0, (size_t)(data ? [data length] : 0), sig.size());
		}
		return [NSData dataWithBytes:sig.data() length:sig.size()];
	} catch (const std::exception &e) {
		say("assistantd: SAP v%d sign failed: %s\n", is_v1 ? 1 : 0, e.what());
		if (error) {
			*error = sap_make_error(-7, e.what());
		}
		return nil;
	}
}

static NSData *
hk_v1_sign(id self, SEL _cmd, NSData *data, NSError **error)
{
	(void)_cmd;
	return sap_sign_common(self, true, data, error);
}

static NSData *
hk_v0_sign(id self, SEL _cmd, NSData *data, NSError **error)
{
	(void)_cmd;
	return sap_sign_common(self, false, data, error);
}

static IMP
hook_method(Class cls, const char *sel_name, IMP replacement)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(sel_name));
	if (m == NULL) {
		return NULL;
	}
	return method_setImplementation(m, replacement);
}

static void
install_siri_sap_hooks(void)
{
	Class v1 = objc_getClass("ADDeviceAuthenticationSessionV1");
	Class v0 = objc_getClass("ADDeviceAuthenticationSessionV0");
	int hooked = 0;

	if (v1 != Nil) {
		(void)hook_method(v1, "init", (IMP)hk_v1_init);
		(void)hook_method(v1, "invalidate", (IMP)hk_v1_invalidate);
		g_v1_dealloc_orig = hook_method(v1, "dealloc", (IMP)hk_v1_dealloc);
		(void)hook_method(v1, "sessionState", (IMP)hk_v1_sessionState);
		(void)hook_method(v1, "handshakeRequestWithCertificateData:error:", (IMP)hk_v1_handshake);
		(void)hook_method(v1, "completeWithHandshakeResponse:error:", (IMP)hk_v1_complete);
		(void)hook_method(v1, "signData:error:", (IMP)hk_v1_sign);
		hooked++;
	}
	if (v0 != Nil) {
		(void)hook_method(v0, "invalidate", (IMP)hk_v0_invalidate);
		g_v0_dealloc_orig = hook_method(v0, "dealloc", (IMP)hk_v0_dealloc);
		(void)hook_method(v0, "sessionState", (IMP)hk_v0_sessionState);
		(void)hook_method(v0, "handshakeRequestWithCertificateData:error:", (IMP)hk_v0_handshake);
		(void)hook_method(v0, "completeWithHandshakeResponse:error:", (IMP)hk_v0_complete);
		(void)hook_method(v0, "signData:error:", (IMP)hk_v0_sign);
		hooked++;
	}
	say("assistantd: SAP v200 auth hooks installed (classes=%d, v1=%d, v0=%d)\n",
	    hooked, v1 != Nil ? 1 : 0, v0 != Nil ? 1 : 0);
}

/* ---- IDS deadlock unblock & 19.2 MHz CoreSpeech StartTime fix ---- */

static void hk_ids_noop(id self, SEL _cmd) { (void)self; (void)_cmd; }
static BOOL hk_ids_ret_no_0(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static BOOL hk_ids_ret_no_1(id self, SEL _cmd, BOOL a) { (void)self; (void)_cmd; (void)a; return NO; }
static BOOL hk_ids_ret_no_4(id self, SEL _cmd, BOOL a, id b, id c, unsigned int d) {
	(void)self; (void)_cmd; (void)a; (void)b; (void)c; (void)d; return NO;
}

static IMP g_cs_start_rec_orig = NULL;
static BOOL
hk_cs_start_recording(id self, SEL _cmd, NSDictionary *settings, NSError **error)
{
	NSDictionary *fixed = settings;
	if (settings != nil && [settings isKindOfClass:[NSDictionary class]] && settings[@"StartTime"] != nil) {
		NSMutableDictionary *m = [settings mutableCopy];
		[m removeObjectForKey:@"StartTime"];
		fixed = m;
	}
	return ((BOOL (*)(id, SEL, NSDictionary *, NSError **))g_cs_start_rec_orig)(self, _cmd, fixed, error);
}

/* Without on-device endpointer assets, Siri enables server-side endpointing which waits ~5.6 s of
 * trailing silence after the last partial recognition before finalizing. Triggering stopSpeechWithOptions:nil
 * after 1.5 s of stable partial results answers sooner, and leaves room for a pause while speaking (850 ms did not)
 * or affecting keyboard dictation (ADDictationConnection is untouched). */
static const int64_t kAutoEndpointDelayNs = 1500LL * NSEC_PER_MSEC;
static _Atomic uint64_t g_ep_gen = 0;
static IMP g_ad_partial_orig = NULL;
static IMP g_ad_recognized_orig = NULL;
static IMP g_ad_stop_speech_orig = NULL;

static void
hk_ad_partial(id self, SEL _cmd, id partial)
{
	if (g_ad_partial_orig != NULL) {
		((void (*)(id, SEL, id))g_ad_partial_orig)(self, _cmd, partial);
	}
	uint64_t gen = atomic_fetch_add(&g_ep_gen, 1) + 1;
	__weak id weakSelf = self;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kAutoEndpointDelayNs),
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		if (atomic_load(&g_ep_gen) != gen) {
			return;
		}
		id strongSelf = weakSelf;
		if (strongSelf == nil) {
			return;
		}
		((void (*)(id, SEL, id))objc_msgSend)(strongSelf, sel_registerName("stopSpeechWithOptions:"), nil);
	});
}

static void
hk_ad_recognized(id self, SEL _cmd, id r, id m, id u)
{
	atomic_fetch_add(&g_ep_gen, 1);
	if (g_ad_recognized_orig != NULL) {
		((void (*)(id, SEL, id, id, id))g_ad_recognized_orig)(self, _cmd, r, m, u);
	}
}

static void
hk_ad_stop_speech(id self, SEL _cmd, id opts)
{
	atomic_fetch_add(&g_ep_gen, 1);
	if (g_ad_stop_speech_orig != NULL) {
		((void (*)(id, SEL, id))g_ad_stop_speech_orig)(self, _cmd, opts);
	}
}

static void
install_siri_runtime_fixes(void)
{
	int ids_hooked = 0;
	int cs_hooked = 0;
	int ep_hooked = 0;

	dlopen("/System/Library/PrivateFrameworks/IDS.framework/IDS", RTLD_LAZY);
	Class ids = objc_getClass("IDSDaemonController");
	if (ids != Nil) {
		if (hook_method(ids, "blockUntilConnected", (IMP)hk_ids_noop) != NULL) ids_hooked++;
		if (hook_method(ids, "_blockUntilSendQueueIsEmpty", (IMP)hk_ids_noop) != NULL) ids_hooked++;
		if (hook_method(ids, "connectToDaemon", (IMP)hk_ids_ret_no_0) != NULL) ids_hooked++;
		if (hook_method(ids, "connectToDaemonWithLaunch:", (IMP)hk_ids_ret_no_1) != NULL) ids_hooked++;
		if (hook_method(ids, "connectToDaemonWithLaunch:services:commands:capabilities:", (IMP)hk_ids_ret_no_4) != NULL) ids_hooked++;
	}

	dlopen("/System/Library/PrivateFrameworks/CoreSpeech.framework/CoreSpeech", RTLD_LAZY);
	Class cs = objc_getClass("CSSpeechController");
	if (cs != Nil) {
		g_cs_start_rec_orig = hook_method(cs, "startRecordingWithSettings:error:", (IMP)hk_cs_start_recording);
		if (g_cs_start_rec_orig != NULL) cs_hooked = 1;
	}

	Class adConn = objc_getClass("ADClientConnection");
	if (adConn != Nil) {
		g_ad_partial_orig = hook_method(adConn, "adSpeechRecognizedPartialResult:", (IMP)hk_ad_partial);
		g_ad_recognized_orig = hook_method(adConn, "adSpeechRecognized:usingSpeechModel:sessionUUID:", (IMP)hk_ad_recognized);
		g_ad_stop_speech_orig = hook_method(adConn, "stopSpeechWithOptions:", (IMP)hk_ad_stop_speech);
		if (g_ad_partial_orig != NULL) ep_hooked = 1;
	}

	say("assistantd: runtime fixes installed (ids_hooks=%d, cs_starttime_fix=%d, auto_endpoint=%d)\n",
	    ids_hooked, cs_hooked, ep_hooked);
}

__attribute__((constructor))
static void
assistantd_init(void)
{
	const char *name = getprogname();
	const struct mach_header_64 *mh;
	const struct load_command *lc;
	intptr_t slide;

	if (name == NULL || strcmp(name, "assistantd") != 0) {
		return;
	}
	console_fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	mh = (const struct mach_header_64 *)_dyld_get_image_header(0);
	slide = _dyld_get_image_vmaddr_slide(0);
	lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;

			if (strcmp(seg->segname, "__TEXT") == 0) {
				main_lo = (uintptr_t)(seg->vmaddr + slide);
				main_hi = main_lo + (uintptr_t)seg->vmsize;
			}
		}
		lc = (const struct load_command *)((const char *)lc + lc->cmdsize);
	}
	install_siri_sap_hooks();
	install_siri_runtime_fixes();
	say("assistantd: fairplayd guard + SAP v200 signer in (MIG %d-%d: %d ms limit)\n",
	    MIG_LOW, MIG_HIGH, WAIT_MS);
}
