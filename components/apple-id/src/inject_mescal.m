/*
 * libhakios.mescal.dylib: inside appstored / itunesstored / AppStore, this makes the App Store's SAP
 * (Mescal) signature -- the one thing that stands between the storefront token and a 200.
 *
 * Why. The storefront-token request (sf-api-token-service/apiToken) is refused 401 because it carries
 * no X-Apple-ActionSignature: on this phone -[AMSMescalSession signData:bag:error:] cannot produce one
 * (its CoreFP returns -42184, an obfuscated check it will not pass without a real FairPlay
 * provisioning, and fairplayd is dead besides). The signature is NOT rooted in the Secure Enclave,
 * though -- it is Apple's software, and ipatool's engine makes an Apple-accepted one by running the
 * macOS CoreFP under emulation (Unicorn, x86 translated to arm64). That engine runs ON THE PHONE now as
 * `sapd` (ios/userland/sapd, cross-built for ios/arm64 on Linux; started by rc.jobs), reached at
 * 127.0.0.1:8099. sapd itself does the small SAP setup handshake with Apple (fpinit/mzstatic) over the
 * phone's own Wi-Fi; nothing runs on a host computer any more.
 *
 * What this does. It replaces -[AMSMescalSession signData:bag:error:] with one that POSTs the bytes to
 * sapd and returns sapd's signature. AMS then does the rest unchanged -- ams_addMescalHeaderWithType:
 * puts the signature in X-Apple-ActionSignature and sends the request -- so the store signs and talks
 * to Apple exactly as a real device would, with the one step it cannot do here delegated to the local
 * sapd. The host and port are a boot constant (localhost).
 */
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "compat_policy.h"

#define SAPD_URL "http://127.0.0.1:8099/sign"   /* sapd runs on the phone itself now (ios/userland/sapd, rc.jobs); no host */

static bool ours;

static void
say(const char *format, ...)
{
	char line[320];
	va_list ap;
	int n, fd;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
	write(2, line, (size_t)n);
}

static pthread_mutex_t g_sapd_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_sapd_retry_after_ms = 0LL;
static int64_t g_sapd_backoff_ms = 0LL;

static int64_t
mescal_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0LL;
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void
mescal_sapd_note_failure(int connect_err)
{
	int64_t base_ms = 3000LL, max_ms = 30000LL;
	rw_sapd_backoff_bounds_ms(connect_err, &base_ms, &max_ms);
	pthread_mutex_lock(&g_sapd_mu);
	if (g_sapd_backoff_ms < base_ms || g_sapd_backoff_ms >= max_ms) {
		g_sapd_backoff_ms = base_ms;
	} else {
		g_sapd_backoff_ms *= 2LL;
		if (g_sapd_backoff_ms > max_ms) g_sapd_backoff_ms = max_ms;
	}
	g_sapd_retry_after_ms = mescal_monotonic_ms() + g_sapd_backoff_ms;
	pthread_mutex_unlock(&g_sapd_mu);
}

static void
mescal_sapd_note_success(void)
{
	pthread_mutex_lock(&g_sapd_mu);
	g_sapd_backoff_ms = 0LL;
	g_sapd_retry_after_ms = 0LL;
	pthread_mutex_unlock(&g_sapd_mu);
}

static void
mescal_set_sock_timeout_ms(int fd, int optname, int64_t ms)
{
	struct timeval tv;
	long sec = 0;
	int usec = 0;
	rw_sock_timeval_from_ms(ms, &sec, &usec);
	tv.tv_sec = sec;
	tv.tv_usec = usec;
	(void)setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv));
}

static bool
mescal_write_all(int fd, const uint8_t *bytes, size_t len)
{
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = send(fd, bytes + off, len - off, 0);
		if (nw < 0 && errno == EINTR) continue;
		if (nw <= 0) return false;
		off += (size_t)nw;
	}
	return true;
}

/* Direct loopback HTTP: no NSURLSession, nsurlsessiond self-IPC, semaphore, or poll(). */
static NSData *
sapd_sign(NSData *data)
{
	if (data == nil || data.length == 0u || data.length > 4u * 1024u * 1024u ||
	    pthread_main_np() != 0 || [NSThread isMainThread]) return nil;
	int64_t now = mescal_monotonic_ms();
	pthread_mutex_lock(&g_sapd_mu);
	bool backed_off = now < g_sapd_retry_after_ms;
	pthread_mutex_unlock(&g_sapd_mu);
	if (backed_off) return nil;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		mescal_sapd_note_failure(errno);
		return nil;
	}
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#ifdef TCP_CONNECTIONTIMEOUT
	int conn_sec = 1;
	(void)setsockopt(fd, IPPROTO_TCP, TCP_CONNECTIONTIMEOUT, &conn_sec, sizeof(conn_sec));
#endif
	mescal_set_sock_timeout_ms(fd, SO_SNDTIMEO, 250);
	mescal_set_sock_timeout_ms(fd, SO_RCVTIMEO, 8000);
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_len = sizeof(sa);
	sa.sin_family = AF_INET;
	sa.sin_port = htons(8099);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int rc;
	do { rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa)); } while (rc < 0 && errno == EINTR);
	if (rc != 0) {
		int err = errno;
		close(fd);
		mescal_sapd_note_failure(err);
		return nil;
	}

	NSString *head = [NSString stringWithFormat:
	    @"POST /sign HTTP/1.1\r\nHost: 127.0.0.1:8099\r\nContent-Type: application/octet-stream\r\n"
	    @"Content-Length: %lu\r\nConnection: close\r\n\r\n", (unsigned long)data.length];
	NSData *hdr = [head dataUsingEncoding:NSUTF8StringEncoding];
	mescal_set_sock_timeout_ms(fd, SO_SNDTIMEO, 8000);
	if (hdr == nil || !mescal_write_all(fd, hdr.bytes, hdr.length) ||
	    !mescal_write_all(fd, data.bytes, data.length)) {
		close(fd);
		mescal_sapd_note_failure(EIO);
		return nil;
	}
	NSMutableData *raw = [NSMutableData dataWithCapacity:4096u];
	uint8_t chunk[4096];
	while (raw.length <= 65536u + 16384u) {
		ssize_t nr = recv(fd, chunk, sizeof(chunk), 0);
		if (nr < 0 && errno == EINTR) continue;
		if (nr < 0) { int err = errno; close(fd); mescal_sapd_note_failure(err); return nil; }
		if (nr == 0) break;
		if (raw.length + (NSUInteger)nr > 65536u + 16384u) {
			close(fd);
			mescal_sapd_note_failure(EMSGSIZE);
			return nil;
		}
		[raw appendBytes:chunk length:(NSUInteger)nr];
	}
	close(fd);
	NSUInteger raw_len = raw.length;
	const uint8_t zero = 0;
	[raw appendBytes:&zero length:1u];
	long status = 0L;
	if (raw_len < 12u || sscanf((const char *)raw.bytes, "HTTP/%*s %ld", &status) != 1) {
		mescal_sapd_note_failure(EIO);
		return nil;
	}
	const uint8_t *bytes = raw.bytes;
	for (NSUInteger i = 0u; i + 3u < raw_len; ++i) {
		if (bytes[i] == '\r' && bytes[i + 1u] == '\n' && bytes[i + 2u] == '\r' && bytes[i + 3u] == '\n') {
			NSUInteger start = i + 4u;
			if (status == 200L && start < raw_len) {
				mescal_sapd_note_success();
				return [NSData dataWithBytes:bytes + start length:raw_len - start];
			}
			break;
		}
	}
	mescal_sapd_note_failure(EIO);
	return nil;
}

static id (*old_signData)(id, SEL, id, id, NSError **);

static id
new_signData(id self, SEL _cmd, id data, id bag, NSError **error)
{
	NSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;

	if (signature.length > 0) {
		say("hakios: mescal: signData %lu bytes -> sapd signature %lu bytes (X-Apple-ActionSignature)\n",
		    (unsigned long)[data length], (unsigned long)signature.length);
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	say("hakios: mescal: signData %lu bytes -> sapd gave nothing, falling back to the device\n",
	    (unsigned long)[data length]);
	return old_signData(self, _cmd, data, bag, error);
}

/*
 * Higher up, and the one that actually matters on iOS 27: +[AMSMescal signaturePromiseFromData:type:bag:]
 * returns a promise of the X-Apple-ActionSignature. The device's own path to it goes through the FairPlay
 * SAP session (getHardwareInfo, then SAPInit, which fails -42605 on this phone), so signData is never
 * reached. Here we skip the whole FairPlay session: take the data this would sign, get the local sapd (phone CoreFP)
 * to sign it, and hand back a finished AMSPromise holding the signature. Same bytes a working device's
 * signData would have produced, so AMS adds the header and amp-api is authorised.
 */
/*
 * "type" is an NSInteger and must be declared as one. This file is ARC, so a parameter declared `id`
 * is retained on entry: declared `id`, the integer 1 went to objc_retain and the App Store died the
 * moment it asked for a signature -- signal 11, far 1, esr 92000005 (a read of address 1), with lr
 * in this library at the third of four retains. It had just drawn Today (18.11).
 */
static id (*old_sig_from_data)(id, SEL, id, NSInteger, id);

static id
new_sig_from_data(id self, SEL _cmd, id data, NSInteger type, id bag)
{
	NSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;
	Class promiseCls = objc_getClass("AMSPromise");

	if (signature.length > 0 && promiseCls != Nil) {
		id promise = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls,
		    sel_registerName("promiseWithResult:"), signature);

		say("hakios: mescal: signaturePromiseFromData %lu bytes -> sapd %lu bytes, finished promise (no FairPlay)\n",
		    (unsigned long)[data length], (unsigned long)signature.length);
		if (promise != nil) {
			return promise;
		}
	}
	say("hakios: mescal: signaturePromiseFromData %lu bytes -> sapd gave nothing (or no AMSPromise), falling back\n",
	    (unsigned long)[data length]);
	return old_sig_from_data(self, _cmd, data, type, bag);
}

/*
 * (12-08) The synchronous form, +[AMSMescal signatureFromData:type:bag:error:]: WeatherDaemon's WDSJWTMescalSigner signs the
 * weather token request with it (weatherd and com.apple.weatherkit.authservice). "type" is an NSInteger (see above).
 */
static id (*old_sig_sync)(id, SEL, id, NSInteger, id, NSError **);

static id
new_sig_sync(id self, SEL _cmd, id data, NSInteger type, id bag, NSError **error)
{
	NSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;

	if (signature.length > 0) {
		say("hakios: mescal: signatureFromData (type %ld) %lu bytes -> sapd %lu bytes (\"%s\")\n", (long)type,
		    (unsigned long)[data length], (unsigned long)signature.length, getprogname());
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	say("hakios: mescal: signatureFromData (type %ld) %lu bytes -> sapd gave nothing, falling back (\"%s\")\n", (long)type,
	    (unsigned long)[data length], getprogname());
	return old_sig_sync(self, _cmd, data, type, bag, error);
}

/*
 * The real signing primitive on iOS 27: -[AMSMescalFairPlay signData:error:]. It is this method that runs
 * the FairPlay crypto -- getHardwareInfo (our C hook), then SAPInit (fails -42605 on this phone), then the
 * signature -- so replacing it outright is what finally bypasses the whole FairPlay SAP session. We hand the
 * bytes to the local sapd and return its signature; the FairPlay path is never taken.
 */
static const void *kHakiosFpStubKey = &kHakiosFpStubKey;
static id (*old_fp_signData)(id, SEL, id, NSError **);

static id
new_fp_signData(id self, SEL _cmd, id data, NSError **error)
{
	bool is_stub = objc_getAssociatedObject(self, kHakiosFpStubKey) != nil;
	NSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;

	if (signature.length > 0) {
		say("hakios: mescal: AMSMescalFairPlay signData %lu bytes -> sapd %lu bytes, no FairPlay (X-Apple-ActionSignature)\n",
		    (unsigned long)[data length], (unsigned long)signature.length);
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	if (is_stub) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain" code:204
			    userInfo:@{ NSLocalizedDescriptionKey: @"sapd loopback unavailable" }];
		}
		return nil;
	}
	say("hakios: mescal: AMSMescalFairPlay signData %lu bytes -> sapd gave nothing, falling back to FairPlay\n",
	    (unsigned long)[data length]);
	return old_fp_signData != NULL ? old_fp_signData(self, _cmd, data, error) : nil;
}

/*
 * The session that holds the FairPlay signer, -[AMSMescalFairPlay initWithMescalType:logKey:error:], runs
 * getHardwareInfo then the obfuscated SAP init (_cp2g1b9ro), which returns -42605 on this phone, so the init
 * returns nil and the signer is never created -- signData is never called. We let the init yield a usable
 * object anyway (a fresh bare instance when the real one fails) and say it isComplete, so AMS goes on to call
 * signData, which we send to sapd. The FairPlay SAP crypto is never needed on the device.
 */
static id (*old_fp_initType)(id, SEL, intptr_t, id, NSError **);

static id
new_fp_initType(id self, SEL _cmd, intptr_t type, id logKey, NSError **error)
{
	NSError *e = nil;
	id result = old_fp_initType(self, _cmd, type, logKey, &e);

	if (result != nil) {
		if (error != NULL) {
			*error = e;
		}
		return result;
	}
	/* the real init failed (SAPInit -42605) and released self; hand back a fresh bare signer for sapd */
	if (error != NULL) {
		*error = nil;
	}
	say("hakios: mescal: AMSMescalFairPlay initWithMescalType failed (SAPInit); a bare signer stands in for sapd\n");
	id stub = class_createInstance(objc_getClass("AMSMescalFairPlay"), 0);
	if (stub != nil) objc_setAssociatedObject(stub, kHakiosFpStubKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return stub;
}

static char (*old_fp_isComplete)(id, SEL);

static char
new_fp_isComplete(id self, SEL _cmd)
{
	if (objc_getAssociatedObject(self, kHakiosFpStubKey) != nil) return 1;
	return old_fp_isComplete != NULL ? old_fp_isComplete(self, _cmd) : 0;
}

static id (*old_fp_primingSig)(id, SEL, id, NSError **);
static id
new_fp_primingSig(id self, SEL _cmd, id data, NSError **error)
{
	if (objc_getAssociatedObject(self, kHakiosFpStubKey) != nil) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain" code:204
			    userInfo:@{ NSLocalizedDescriptionKey: @"sapd loopback unavailable" }];
		}
		return nil;
	}
	return old_fp_primingSig != NULL ? old_fp_primingSig(self, _cmd, data, error) : nil;
}

static void (*old_fp_teardown)(id, SEL);
static void
new_fp_teardown(id self, SEL _cmd)
{
	if (objc_getAssociatedObject(self, kHakiosFpStubKey) != nil) return;
	if (old_fp_teardown != NULL) old_fp_teardown(self, _cmd);
}

/*
 * The session-level signer, -[AMSMescalSession signData:bag:] (the real selector; there is no :error:).
 * This is what AMSMescal reaches to turn the request bytes into the X-Apple-ActionSignature; send those
 * bytes to sapd, whose emulated CoreFP did the whole SAP setup, and return its signature.
 */
static id (*old_session_signData)(id, SEL, id, id);

static id
new_session_signData(id self, SEL _cmd, id data, id bag)
{
	NSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;
	Class promiseCls = objc_getClass("AMSPromise");

	if (signature.length > 0 && promiseCls != Nil) {
		/* signData:bag: is async: it returns a Promise<Data>, and the caller sends it -thenWithBlock:.
		 * Hand back a finished AMSPromise holding sapd's signature, not the raw bytes (that crashed with
		 * -[OS_dispatch_data thenWithBlock:] unrecognized selector). */
		id promise = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls,
		    sel_registerName("promiseWithResult:"), signature);

		say("hakios: mescal: -[AMSMescalSession signData:bag:] %lu bytes -> sapd %lu bytes, finished promise\n",
		    (unsigned long)[data length], (unsigned long)signature.length);
		if (promise != nil) {
			return promise;
		}
	}
	say("hakios: mescal: -[AMSMescalSession signData:bag:] %lu bytes -> sapd gave nothing, falling back\n",
	    (unsigned long)[data length]);
	return old_session_signData(self, _cmd, data, bag);
}

/* the SAP handshake steps on AMSMescalFairPlay, logged so the flow before signData is visible */
static id (*old_fp_exchange)(id, SEL, id, NSError **);
static id
new_fp_exchange(id self, SEL _cmd, id data, NSError **error)
{
	say("hakios: mescal: AMSMescalFairPlay exchangeData called (%lu bytes) -- SAP handshake step\n",
	    (unsigned long)[data length]);
	return old_fp_exchange(self, _cmd, data, error);
}

/*
 * PRIVATE ACCESS TOKENS, refused at once. Before it uses the storefront token, AppleMediaServices asks for
 * a media token backed by a Private Access Token: -[AMSMediaTokenService _fetchPatBasedToken:...] makes an
 * NSPPrivateAccessTokenFetcher with the challenge it keeps (in /var, which survives a reboot now) and calls
 * -fetchTokenWithQueue:completionHandler:, which goes to networkserviceproxy. A token needs Apple's
 * attestation of the device, which this phone cannot give, and the daemon never answers at all -- it sits in
 * its run loop -- so AMS waits out its 30-second promise ("Error fetching Private Access Token: Promise Timed
 * Out") and only then fetches the storefront token, which comes in 0.2 s. Every launch of the App Store spent
 * those 30 s on "Loading...". Measured in the App Store: the fetch called at 0.6 ms, the fallback at 30405 ms.
 *
 * Where Private Access Tokens are not available, the fetcher fails, and AMS falls back at once. So the
 * fetcher fails here, on the queue it was given, with the completion's own shape: (NSData *token, NSError *).
 * A completion of any other shape is passed through untouched.
 */
static void (*old_pat_fetch)(id, SEL, dispatch_queue_t, id);
static bool pat_hooked;

static const char *
block_signature(id block)
{
	struct {
		void *isa;
		int flags, reserved;
		void *invoke;
		struct {
			unsigned long reserved, size;
			void *rest[3];
		} *descriptor;
	} *b = (__bridge void *)block;

	if (block == nil || (b->flags & (1 << 30)) == 0) {
		return NULL;
	}
	return (const char *)b->descriptor->rest[(b->flags & (1 << 25)) != 0 ? 2 : 0];
}

static void
new_pat_fetch(id self, SEL cmd, dispatch_queue_t queue, id handler)
{
	const char *signature = block_signature(handler);
	static int told;

	if (signature == NULL || strcmp(signature, "v24@?0@\"NSData\"8@\"NSError\"16") != 0) {
		old_pat_fetch(self, cmd, queue, handler);
		return;
	}
	if (told < 3) {
		told++;
		say("hakios: mescal: a Private Access Token is asked for: refused at once (none can be had here)\n");
	}
	void (^done)(NSData *, NSError *) = handler;
	NSError *error = [NSError errorWithDomain:@"NSPErrorDomain" code:1 userInfo:@{
		NSLocalizedDescriptionKey: @"Private Access Tokens are not available on this device" }];
	dispatch_async(queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
		done(nil, error);
	});
}

static void
hook_pat_fetcher(void)
{
	Class fetcher = objc_getClass("NSPPrivateAccessTokenFetcher");
	Method method = fetcher != Nil ? class_getInstanceMethod(fetcher,
	    sel_registerName("fetchTokenWithQueue:completionHandler:")) : NULL;

	if (pat_hooked || method == NULL) {
		return;
	}
	pat_hooked = true;
	old_pat_fetch = (void (*)(id, SEL, dispatch_queue_t, id))method_getImplementation(method);
	method_setImplementation(method, (IMP)new_pat_fetch);
	say("hakios: mescal: -[NSPPrivateAccessTokenFetcher fetchTokenWithQueue:completionHandler:] refuses at once\n");
}

static pthread_mutex_t mescal_lock = PTHREAD_MUTEX_INITIALIZER;
static bool mescal_hooked;
static bool mescal_late_pending;
static bool pat_late_pending;
static dispatch_queue_t mescal_rehook_queue = NULL;

static void
hook_mescal_classes(void)
{
	Class cls;
	Method method;

	pthread_mutex_lock(&mescal_lock);
	if (__atomic_load_n(&mescal_hooked, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&mescal_lock);
		return;
	}
	ours = objc_getClass("AMSMescalSession") != Nil || objc_getClass("AMSMescal") != Nil ||
	    objc_getClass("AMSMescalFairPlay") != Nil;
	if (!ours) {
		pthread_mutex_unlock(&mescal_lock);
		return;
	}
	__atomic_store_n(&mescal_hooked, true, __ATOMIC_RELEASE);
	cls = objc_getClass("AMSMescalSession");
	method = cls != NULL ? class_getInstanceMethod(cls, sel_registerName("signData:bag:error:")) : NULL;
	if (method != NULL) {
		old_signData = (id (*)(id, SEL, id, id, NSError **))method_getImplementation(method);
		method_setImplementation(method, (IMP)new_signData);
		say("hakios: mescal: -[AMSMescalSession signData:bag:error:] now delegates to sapd at " SAPD_URL "\n");
	} else {
		say("hakios: mescal: AMSMescalSession -signData:bag:error: not found (will rely on the promise hook)\n");
	}
	/* the one that matters on iOS 27: the whole-signature class method, hooked to answer sapd's bytes */
	{
		Class mescal = objc_getClass("AMSMescal");
		Method cm = mescal != Nil ? class_getClassMethod(mescal,
		    sel_registerName("signaturePromiseFromData:type:bag:")) : NULL;

		if (cm != NULL) {
			old_sig_from_data = (id (*)(id, SEL, id, NSInteger, id))method_getImplementation(cm);
			method_setImplementation(cm, (IMP)new_sig_from_data);
			say("hakios: mescal: +[AMSMescal signaturePromiseFromData:type:bag:] now returns sapd's "
			    "signature (bypasses the FairPlay SAP session)\n");
		} else {
			say("hakios: mescal: +[AMSMescal signaturePromiseFromData:type:bag:] not found\n");
		}
	}
	/* (12-08) the synchronous whole-signature class method: Weather's (WeatherDaemon's WDSJWTMescalSigner) */
	{
		Class mescal = objc_getClass("AMSMescal");
		Method cm = mescal != Nil ? class_getClassMethod(mescal, sel_registerName("signatureFromData:type:bag:error:")) : NULL;

		if (cm != NULL) {
			old_sig_sync = (id (*)(id, SEL, id, NSInteger, id, NSError **))method_getImplementation(cm);
			method_setImplementation(cm, (IMP)new_sig_sync);
			say("hakios: mescal: +[AMSMescal signatureFromData:type:bag:error:] now returns sapd's signature\n");
		} else {
			say("hakios: mescal: +[AMSMescal signatureFromData:type:bag:error:] not found\n");
		}
	}
	/* the primitive that actually runs the FairPlay crypto -- replacing it is what makes amp-api authorise */
	{
		Class fp = objc_getClass("AMSMescalFairPlay");
		Method fpm = fp != Nil ? class_getInstanceMethod(fp, sel_registerName("signData:error:")) : NULL;

		if (fpm != NULL) {
			old_fp_signData = (id (*)(id, SEL, id, NSError **))method_getImplementation(fpm);
			method_setImplementation(fpm, (IMP)new_fp_signData);
			say("hakios: mescal: -[AMSMescalFairPlay signData:error:] now delegates to sapd (bypasses FairPlay crypto)\n");
		} else {
			say("hakios: mescal: -[AMSMescalFairPlay signData:error:] not found\n");
		}
		/* let the signer be created and look ready despite the FairPlay SAP init failing */
		if (fp != Nil) {
			Method im = class_getInstanceMethod(fp, sel_registerName("initWithMescalType:logKey:error:"));
			Method cm2 = class_getInstanceMethod(fp, sel_registerName("isComplete"));
			Method pm = class_getInstanceMethod(fp, sel_registerName("primingSignatureForData:error:"));
			Method td = class_getInstanceMethod(fp, sel_registerName("_teardownSession"));

			if (im != NULL) {
				old_fp_initType = (id (*)(id, SEL, intptr_t, id, NSError **))method_getImplementation(im);
				method_setImplementation(im, (IMP)new_fp_initType);
				say("hakios: mescal: -[AMSMescalFairPlay initWithMescalType:logKey:error:] survives SAPInit failure\n");
			}
			if (cm2 != NULL) {
				old_fp_isComplete = (char (*)(id, SEL))method_getImplementation(cm2);
				method_setImplementation(cm2, (IMP)new_fp_isComplete);
				say("hakios: mescal: -[AMSMescalFairPlay isComplete] preserves native sessions and answers YES for stubs\n");
			}
			if (pm != NULL) {
				old_fp_primingSig = (id (*)(id, SEL, id, NSError **))method_getImplementation(pm);
				method_setImplementation(pm, (IMP)new_fp_primingSig);
			}
			if (td != NULL) {
				old_fp_teardown = (void (*)(id, SEL))method_getImplementation(td);
				method_setImplementation(td, (IMP)new_fp_teardown);
			}
			{
				Method em = class_getInstanceMethod(fp, sel_registerName("exchangeData:error:"));

				if (em != NULL) {
					old_fp_exchange = (id (*)(id, SEL, id, NSError **))method_getImplementation(em);
					method_setImplementation(em, (IMP)new_fp_exchange);
				}
			}
		}
	}
	/* the session-level sign is the one AMSMescal reaches; route it to sapd */
	{
		Class ss = objc_getClass("AMSMescalSession");
		Method sm = ss != Nil ? class_getInstanceMethod(ss, sel_registerName("signData:bag:")) : NULL;

		if (sm != NULL) {
			old_session_signData = (id (*)(id, SEL, id, id))method_getImplementation(sm);
			method_setImplementation(sm, (IMP)new_session_signData);
			say("hakios: mescal: -[AMSMescalSession signData:bag:] now delegates to sapd\n");
		} else {
			say("hakios: mescal: -[AMSMescalSession signData:bag:] not found\n");
		}
	}
	pthread_mutex_unlock(&mescal_lock);
}

__attribute__((visibility("default"))) void
hakios_mescal_ensure_hooked(void)
{
	if (!__atomic_load_n(&mescal_hooked, __ATOMIC_ACQUIRE)) {
		hook_mescal_classes();
	}
}

/* AppleMediaServices can be mapped before libobjc has registered its classes. Never wait or call
 * libobjc under dyld's loader lock: retry on a dispatch queue for a bounded 80 ms instead. */
static void
schedule_late_mescal_hook(unsigned remaining)
{
	if (remaining == 0 || __atomic_load_n(&mescal_hooked, __ATOMIC_ACQUIRE) ||
	    __atomic_exchange_n(&mescal_late_pending, true, __ATOMIC_ACQ_REL)) {
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC), mescal_rehook_queue, ^{
		__atomic_store_n(&mescal_late_pending, false, __ATOMIC_RELEASE);
		hook_mescal_classes();
		if (!__atomic_load_n(&mescal_hooked, __ATOMIC_ACQUIRE)) {
			schedule_late_mescal_hook(remaining - 1);
		}
	});
}

/*
 * NetworkServiceProxy and (in accountsd / Preferences) AppleMediaServices arrive lazily after this
 * library. Under dyld's loader lock we only read the Mach-O LC_ID_DYLIB name (never call libobjc on
 * arbitrary images). For AppleMediaServices we defer hook_mescal_classes() via dispatch_async so it
 * runs after dyld + libobjc finish registering the framework's classes (and apple_auth_hooks.m also
 * calls hakios_mescal_ensure_hooked() synchronously as soon as AMS classes appear).
 */
static void
schedule_late_pat_hook(void)
{
	if (pat_hooked || __atomic_exchange_n(&pat_late_pending, true, __ATOMIC_ACQ_REL)) return;
	dispatch_async(mescal_rehook_queue, ^{
		__atomic_store_n(&pat_late_pending, false, __ATOMIC_RELEASE);
		hook_pat_fetcher();
	});
}

static void
pat_image_added(const struct mach_header *header, __unused intptr_t slide)
{
	const struct load_command *command;
	const char *name = NULL, *base;

	if ((pat_hooked && __atomic_load_n(&mescal_hooked, __ATOMIC_ACQUIRE)) ||
	    header == NULL || header->magic != MH_MAGIC_64) {
		return;
	}
	command = (const struct load_command *)((const struct mach_header_64 *)(const void *)header + 1);
	for (uint32_t i = 0; i < header->ncmds; i++) {
		if (command->cmd == LC_ID_DYLIB) {
			name = (const char *)command + ((const struct dylib_command *)(const void *)command)->dylib.name.offset;
			break;
		}
		command = (const struct load_command *)(const void *)((const char *)command + command->cmdsize);
	}
	base = name != NULL ? strrchr(name, '/') : NULL;
	if (base != NULL) {
		if (!pat_hooked && strcmp(base + 1, "NetworkServiceProxy") == 0) {
			schedule_late_pat_hook();
		} else if (!__atomic_load_n(&mescal_hooked, __ATOMIC_ACQUIRE) &&
		    strcmp(base + 1, "AppleMediaServices") == 0) {
			schedule_late_mescal_hook(8);
		}
	}
}

__attribute__((constructor))
static void
hakios_mescal_init(void)
{
	const char *name = getprogname();

	mescal_rehook_queue = dispatch_queue_create("org.unixnu.apple-auth-store.mescal-rehook", DISPATCH_QUEUE_SERIAL);
	hook_mescal_classes();
	say("hakios: mescal: ours is in, loaded by \"%s\"%s\n", name != NULL ? name : "(null)",
	    ours ? "" : " (watching for lazy AppleMediaServices)");
	_dyld_register_func_for_add_image(pat_image_added);
}
