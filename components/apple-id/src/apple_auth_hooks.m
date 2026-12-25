/*
 * apple_auth_hooks.m -- Linked into /hakios/lib/libhakios-applecompat.dylib alongside inject_applecompat.m.
 *
 * Implements the non-SEP Apple ID, iCloud, optional Mac NAC signer relay, and standalone APNs identity
 * compatibility layer for ios-hyper (iOS 27.0 / 24A437), adapted from GIT-LINCC/nx789j-hakios-ios26
 * (userland/inject_store26.m) and UniXNU/UniXNU (scripts/apple-auth-compat/ios_auth_compat.m):
 *
 *   1. Non-SEP Keychain protection-class mapping (akpu / SecAccessControl -> cku) via DYLD_INTERPOSE on
 *      SecItemAdd / SecItemUpdate for binaries that bind Security.framework directly (apsd, com.apple.sbd,
 *      akd, etc.; accountsd & AuthKit shared-cache calls are handled by inject_applecompat.m).
 *   2. Loopback Anisette-v3 relay (hakios-anisetted on 127.0.0.1:6969), BAA exemption (AKDevice,
 *      AKStrongDeviceIdentitySigner, AKNativeAnisetteService), GSA 4-tuple & AIASSession Request.cpd
 *      alignment, and strict HTTPS *.icloud.com + cloudd C2RequestOptions header alignment.
 *   3. Optional loopback Mac NAC signer bridge (AAAbsintheSigner -> 127.0.0.1:<port> via
 *      /private/var/db/hakios-auth/nac_signer.conf, root-owned, matching tools/apple-auth/macos_nac_relay.m);
 *      cleanly skips in-process Absinthe (omitting X-MMe-Nas-E: -42184) when no NAC bridge is active.
 *   4. Standalone APNs PKCS#12 client identity loader in apsd (SecPKCS12Import from
 *      /private/var/db/hakios-auth/apns_identity.p12 or /private/var/mobile/Library/ApplePushService/apns_identity.p12,
 *      0600 mobile:mobile) + APSIdentityUtilities BAA opt-out + APSKeychainClientIdentityProvider hooks.
 *
 * Activation:
 *   - Disabled unconditionally if /private/var/db/hakios-auth/disable_auth_compat exists.
 *   - iCloud/Auth/NAC: boot-arg apple_auth=1 or apple_icloud=1, OR /private/var/db/hakios-auth/enable_auth_compat.
 *   - Standalone APNs: boot-arg apple_auth=1 or apple_apns=1, OR /private/var/db/hakios-auth/enable_auth_compat,
 *     OR presence of a valid 0600 apns_identity.p12 file in apsd.
 *
 * Zero PrivateFrameworks static links; zero PII/credential logging.
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <dispatch/dispatch.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <os/log.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/bootstrap.h>
#include <mach-o/dyld.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "hakios_anisette_util.h"
#include "compat_policy.h"
#include "fp_dead_xpc.h"

extern xpc_connection_t xpc_connection_create_mach_service(const char *name,
    dispatch_queue_t targetq, uint64_t flags);
extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *sp);
extern kern_return_t bootstrap_look_up2(mach_port_t bp, const char *name, mach_port_t *sp,
    pid_t pid, uint64_t flags);

#define HAKIOS_AUTH_RETRY_TTL_MS    5000LL
#define HAKIOS_AUTH_ANISETTE_TTL_MS 2000LL

#define HAKIOS_DYLD_INTERPOSE(_replacement, _replacee)                                    \
	__attribute__((used)) static struct {                                                 \
		const void *replacement;                                                          \
		const void *replacee;                                                             \
	} _hakios_interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = {    \
		(const void *)(uintptr_t)&_replacement,                                           \
		(const void *)(uintptr_t)&_replacee,                                              \
	}

static char g_proc[64] = "";
static bool g_disabled = false;
static bool g_icloud_on = false;
static bool g_auth_master_on = false;
static bool g_nac_local_on = false;
static bool g_apns_on = false;
static bool g_is_akd = false;
static bool g_is_apsd = false;
static bool g_is_cloudd = false;
static bool g_cloudd_persona_on = false;
static bool g_is_passwords = false;
static bool g_is_preferences = false;
static bool g_is_accountsd = false;
static bool g_is_store_proc = false;
static bool g_is_fp_guard_only = false;
static bool g_fp_guard_on = false;
static bool g_fp_active = false;
static bool g_passd_active = false;
static bool g_ne_vpn_on = false;
static bool g_is_icloud_auth_client = false;
static bool g_needs_kc_interpose = false;
static bool g_store_variant_b_on = false;
static bool g_installd_fp_on = false;

void hakios_install_store_variant_b(void);
void hakios_install_installd_fp(void);

static int64_t
hakios_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0LL;
	}
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool
hakios_is_main_thread(void)
{
	return pthread_main_np() != 0 || [NSThread isMainThread];
}

static void
hakios_set_sock_timeout_ms(int fd, int optname, int64_t ms)
{
	struct timeval tv;
	long sec = 0;
	int usec = 0;
	rw_sock_timeval_from_ms(ms, &sec, &usec);
	tv.tv_sec = sec;
	tv.tv_usec = usec;
	(void)setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv));
}

static void
hakios_configure_loopback_socket(int fd, int connect_ms, int io_ms)
{
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#ifdef TCP_CONNECTIONTIMEOUT
	int conn_sec = rw_loopback_connect_timeout_sec(connect_ms);
	(void)setsockopt(fd, IPPROTO_TCP, TCP_CONNECTIONTIMEOUT, &conn_sec, sizeof(conn_sec));
#endif
	int snd_ms = (connect_ms > 0 && (io_ms <= 0 || connect_ms < io_ms)) ? connect_ms : io_ms;
	hakios_set_sock_timeout_ms(fd, SO_SNDTIMEO, snd_ms > 0 ? snd_ms : 250);
	hakios_set_sock_timeout_ms(fd, SO_RCVTIMEO, io_ms > 0 ? io_ms : 250);
}

static os_log_t
hakios_os_log_handle(void)
{
	static os_log_t s_log = NULL;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		s_log = os_log_create("org.unixnu.apple-auth-store", "compat");
	});
	return s_log != NULL ? s_log : OS_LOG_DEFAULT;
}

static void
hakios_say(const char *fmt, ...)
{
	char line[320];
	va_list ap;
	int n = snprintf(line, sizeof(line), "hakios: appleauth(%s): ", g_proc[0] ? g_proc : "?");
	if (n < 0 || (size_t)n >= sizeof(line)) return;
	va_start(ap, fmt);
	int body = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (body < 0) return;
	size_t len = (size_t)n + (size_t)body;
	if (len >= sizeof(line)) len = sizeof(line) - 1u;
	while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) len--;
	line[len] = '\0';
	if (len > 0u) os_log_with_type(hakios_os_log_handle(), OS_LOG_TYPE_DEFAULT, "%{public}s", line);
}

static int
hakios_open_retry(const char *path, int flags)
{
	int fd;
	do {
		fd = open(path, flags, 0);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

static bool
hakios_file_exists_nofollow(const char *path)
{
	struct stat st;
	return lstat(path, &st) == 0;
}

static bool
hakios_boot_arg_one(const char *key)
{
	char args[1024] = { 0 };
	size_t len = sizeof(args) - 1u, klen = strlen(key);
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return false;
	}
	for (const char *p = args; (p = strstr(p, key)) != NULL; p += klen) {
		if ((p == args || p[-1] == ' ' || p[-1] == '\t') && p[klen] == '=' && p[klen + 1] == '1' &&
		    (p[klen + 2] == '\0' || p[klen + 2] == ' ' || p[klen + 2] == '\t')) {
			return true;
		}
	}
	return false;
}

static bool
hakios_boot_arg_zero(const char *key)
{
	char args[1024] = { 0 };
	size_t len = sizeof(args) - 1u, klen = strlen(key);
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return false;
	}
	for (const char *p = args; (p = strstr(p, key)) != NULL; p += klen) {
		if ((p == args || p[-1] == ' ' || p[-1] == '\t') && p[klen] == '=' && p[klen + 1] == '0' &&
		    (p[klen + 2] == '\0' || p[klen + 2] == ' ' || p[klen + 2] == '\t')) {
			return true;
		}
	}
	return false;
}

static bool
hakios_swizzle_method(const char *cls_name, const char *sel_name, bool is_class_method,
                      IMP replacement, IMP *orig_out)
{
	if (orig_out != NULL && __atomic_load_n(orig_out, __ATOMIC_ACQUIRE) != NULL) {
		return true;
	}
	Class cls = objc_getClass(cls_name);
	if (cls == Nil) {
		return false;
	}
	SEL sel = sel_registerName(sel_name);
	Method m = is_class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (m == NULL) {
		return false;
	}
	IMP cur = method_getImplementation(m);
	if (cur == replacement) {
		return true;
	}
	IMP prev = method_setImplementation(m, replacement);
	if (orig_out != NULL) {
		__atomic_store_n(orig_out, prev, __ATOMIC_RELEASE);
	}
	return prev != NULL;
}

static void
hakios_dict_set_ci(NSMutableDictionary *dict, NSString *key, id value)
{
	if (dict == nil || key == nil || value == nil) {
		return;
	}
	NSMutableArray *toRemove = nil;
	for (id existing in dict) {
		if ([existing isKindOfClass:[NSString class]] &&
		    [(NSString *)existing caseInsensitiveCompare:key] == NSOrderedSame &&
		    ![(NSString *)existing isEqualToString:key]) {
			if (toRemove == nil) {
				toRemove = [NSMutableArray arrayWithCapacity:2];
			}
			[toRemove addObject:existing];
		}
	}
	if (toRemove != nil) {
		[dict removeObjectsForKeys:toRemove];
	}
	dict[key] = value;
}

/* ============================================================================
 * Module 1: Non-SEP Keychain Protection-Class Mapping (DYLD_INTERPOSE)
 *   Catches direct Security.framework callers in apsd, com.apple.sbd, akd, etc.
 *   Never modifies items with kSecAttrTokenID (Secure Enclave hardware keys).
 * ============================================================================ */

static _Thread_local int t_in_sec_item = 0;

static CFDictionaryRef
hakios_adjust_kc_dict(CFDictionaryRef dict)
{
	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	if (CFDictionaryGetValue(dict, kSecAttrTokenID) != NULL) {
		return NULL;
	}
	CFTypeRef ac = CFDictionaryGetValue(dict, kSecAttrAccessControl);
	CFTypeRef acc = CFDictionaryGetValue(dict, kSecAttrAccessible);
	bool is_akpu = (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
	                CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly));
	if (ac == NULL && !is_akpu) {
		return NULL;
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
	if (copy == NULL) {
		return NULL;
	}
	if (ac != NULL) {
		CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
	}
	CFTypeRef syncVal = CFDictionaryGetValue(copy, kSecAttrSynchronizable);
	bool is_sync = (syncVal != NULL && CFEqual(syncVal, kCFBooleanTrue));
	CFDictionarySetValue(copy, kSecAttrAccessible,
	    is_sync ? kSecAttrAccessibleAfterFirstUnlock : kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
	return copy;
}

static OSStatus
hakios_SecItemAdd(CFDictionaryRef attributes, CFTypeRef *result)
{
	if (g_disabled || !g_needs_kc_interpose || t_in_sec_item > 0) {
		return SecItemAdd(attributes, result);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = hakios_adjust_kc_dict(attributes);
	OSStatus st = SecItemAdd(adj != NULL ? adj : attributes, result);
	if (adj != NULL) {
		CFRelease(adj);
	}
	t_in_sec_item--;
	return st;
}

static OSStatus
hakios_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attributesToUpdate)
{
	if (g_disabled || !g_needs_kc_interpose || t_in_sec_item > 0) {
		return SecItemUpdate(query, attributesToUpdate);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = hakios_adjust_kc_dict(attributesToUpdate);
	OSStatus st = SecItemUpdate(query, adj != NULL ? adj : attributesToUpdate);
	if (adj != NULL) {
		CFRelease(adj);
	}
	t_in_sec_item--;
	return st;
}

HAKIOS_DYLD_INTERPOSE(hakios_SecItemAdd, SecItemAdd);
HAKIOS_DYLD_INTERPOSE(hakios_SecItemUpdate, SecItemUpdate);

/* ============================================================================
 * Module 2: Loopback Anisette-v3 Client, BAA Exemption & GSA/iCloud Alignment
 * ============================================================================ */

static pthread_mutex_t g_ani_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_ani_url_cached[256] = "";
static int64_t g_ani_url_checked_ms = 0LL;
static NSDictionary *g_ani_hdrs_cached = nil;
static int64_t g_ani_hdrs_cached_ms = 0LL;
static volatile int g_ani_warmup_inflight = 0;
static volatile int g_ams_warmup_inflight = 0;

static bool
hakios_read_anisette_url(char *out, size_t cap)
{
	if (g_disabled || !g_icloud_on) {
		return false;
	}
	int64_t now = hakios_monotonic_ms();
	pthread_mutex_lock(&g_ani_mu);
	if (g_ani_url_checked_ms != 0LL && (now - g_ani_url_checked_ms) < HAKIOS_AUTH_RETRY_TTL_MS) {
		bool ok = (g_ani_url_cached[0] != '\0');
		if (ok && out != NULL && cap > 0u) {
			strlcpy(out, g_ani_url_cached, cap);
		}
		pthread_mutex_unlock(&g_ani_mu);
		return ok;
	}
	pthread_mutex_unlock(&g_ani_mu);

	char url_buf[256];
	url_buf[0] = '\0';
	if (!hakios_file_exists_nofollow(HAKIOS_AUTH_DISABLE_PATH)) {
		int fd = hakios_open_retry(HAKIOS_AUTH_ANISETTE_URL_PATH,
		    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		if (fd >= 0) {
			struct stat st;
			if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 512) {
				char raw[512];
				ssize_t n = read(fd, raw, sizeof(raw) - 1u);
				if (n > 0) {
					raw[n] = '\0';
					(void)rw_anisette_sanitize_url(raw, url_buf, sizeof(url_buf));
				}
			}
			close(fd);
		} else if (rw_anisette_open_err_uses_default(errno)) {
			strlcpy(url_buf, HAKIOS_AUTH_DEFAULT_ANISETTE, sizeof(url_buf));
		}
	}

	pthread_mutex_lock(&g_ani_mu);
	strlcpy(g_ani_url_cached, url_buf, sizeof(g_ani_url_cached));
	g_ani_url_checked_ms = now;
	bool ok = (g_ani_url_cached[0] != '\0');
	if (ok && out != NULL && cap > 0u) {
		strlcpy(out, g_ani_url_cached, cap);
	}
	pthread_mutex_unlock(&g_ani_mu);
	return ok;
}

static bool
hakios_is_gsa_url(NSURL *url)
{
	if (url == nil) return false;
	return hakios_is_gsa_host(url.scheme.UTF8String, url.host.UTF8String);
}

static bool
hakios_is_icloud_https_url(NSURL *url)
{
	if (url == nil) return false;
	return hakios_is_icloud_https_host(url.scheme.UTF8String, url.host.UTF8String);
}

static bool
hakios_is_icloud_content_url(NSURL *url)
{
	if (url == nil) return false;
	return hakios_is_icloud_content_host(url.host.UTF8String);
}

static NSDictionary *
hakios_loopback_anisette_get(const char *override_path, bool bypass_cache)
{
	char url_str[256];
	if (!hakios_read_anisette_url(url_str, sizeof(url_str))) {
		return nil;
	}
	int64_t now = hakios_monotonic_ms();
	if (!bypass_cache && override_path == NULL) {
		pthread_mutex_lock(&g_ani_mu);
		if (g_ani_hdrs_cached != nil && (now - g_ani_hdrs_cached_ms) < HAKIOS_AUTH_ANISETTE_TTL_MS) {
			NSDictionary *copy = g_ani_hdrs_cached;
			pthread_mutex_unlock(&g_ani_mu);
			return copy;
		}
		pthread_mutex_unlock(&g_ani_mu);
	}

	char host[128], path[128];
	uint16_t port = 0;
	if (!rw_anisette_parse_http_endpoint(url_str, host, sizeof(host), &port, path, sizeof(path)) ||
	    !rw_anisette_is_loopback_url(url_str)) {
		return nil;
	}
	const char *req_path = (override_path != NULL && override_path[0] == '/') ? override_path : path;

	bool is_main = hakios_is_main_thread();
	int io_ms = (int)rw_sync_http_loopback_timeout_ms(25, is_main);
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		hakios_say("anisette socket() failed errno=%d", errno);
		return nil;
	}
	hakios_configure_loopback_socket(fd, is_main ? 80 : 1000, io_ms);

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_len = sizeof(sa);
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int64_t t0 = hakios_monotonic_ms();
	int rc;
	do { rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa)); } while (rc < 0 && errno == EINTR);
	if (rc != 0) {
		int e = errno;
		close(fd);
		hakios_say("anisette connect 127.0.0.1:%u failed errno=%d (%s)", (unsigned)port, e, strerror(e));
		if (is_main && __atomic_exchange_n(&g_ani_warmup_inflight, 1, __ATOMIC_ACQ_REL) == 0) {
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				@autoreleasepool { (void)hakios_loopback_anisette_get(override_path, bypass_cache); }
				__atomic_store_n(&g_ani_warmup_inflight, 0, __ATOMIC_RELEASE);
			});
		}
		return nil;
	}
	char req[384];
	int req_len = snprintf(req, sizeof(req),
	    "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
	    req_path, (unsigned)port);
	if (req_len <= 0 || send(fd, req, (size_t)req_len, 0) != req_len) {
		int e = errno;
		close(fd);
		hakios_say("anisette send failed errno=%d", e);
		return nil;
	}

	char resp[8192];
	size_t total = 0u;
	int last_err = 0;
	while (total + 1u < sizeof(resp)) {
		ssize_t r = recv(fd, resp + total, sizeof(resp) - 1u - total, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r < 0) { last_err = errno; break; }
		if (r == 0) break;
		total += (size_t)r;
	}
	close(fd);
	resp[total] = '\0';
	int64_t elapsed = hakios_monotonic_ms() - t0;

	char *body = strstr(resp, "\r\n\r\n");
	if (body == NULL) {
		hakios_say("anisette GET %s bad/empty resp (bytes=%zu errno=%d %lldms)",
		    req_path, total, last_err, (long long)elapsed);
		return nil;
	}
	char status_line[64];
	size_t slen = 0;
	while (slen + 1u < sizeof(status_line) && resp[slen] != '\0' && resp[slen] != '\r' && resp[slen] != '\n') {
		status_line[slen] = resp[slen];
		slen++;
	}
	status_line[slen] = '\0';
	body += 4;
	size_t body_len = total - (size_t)(body - resp);
	if (body_len < 2u) {
		hakios_say("anisette GET %s short body (%s, %lldms)", req_path, status_line, (long long)elapsed);
		return nil;
	}

	NSData *jsonData = [NSData dataWithBytes:body length:body_len];
	id parsed = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		hakios_say("anisette GET %s non-JSON (%s, %lldms)", req_path, status_line, (long long)elapsed);
		return nil;
	}
	NSDictionary *dict = (NSDictionary *)parsed;
	if (![dict[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] ||
	    ![dict[@"X-Apple-I-MD"] isKindOfClass:[NSString class]]) {
		hakios_say("anisette GET %s missing MD keys (%s, %lldms)", req_path, status_line, (long long)elapsed);
		return nil;
	}

	static int s_ok_logged = 0;
	if (__atomic_add_fetch(&s_ok_logged, 1, __ATOMIC_RELAXED) <= 3) {
		hakios_say("anisette GET %s OK (%lldms, gsaCi=%d gsaDevId=%d)",
		    req_path, (long long)elapsed,
		    dict[@"X-Hakios-GSA-Client-Info"] != nil ? 1 : 0,
		    dict[@"X-Hakios-GSA-Device-Id"] != nil ? 1 : 0);
	}

	pthread_mutex_lock(&g_ani_mu);
	g_ani_hdrs_cached = [dict copy];
	g_ani_hdrs_cached_ms = hakios_monotonic_ms();
	pthread_mutex_unlock(&g_ani_mu);
	return g_ani_hdrs_cached;
}

static NSDictionary *
hakios_fetch_anisette_headers(void)
{
	return hakios_loopback_anisette_get(NULL, false);
}

static bool
hakios_reprovision_anisette(void)
{
	return hakios_loopback_anisette_get("/reprovision", true) != nil;
}

static NSString *
hakios_gsa_client_info(NSDictionary *hdrs)
{
	id v = hdrs[@"X-Redwood-GSA-Client-Info"] ?: hdrs[@"X-Hakios-GSA-Client-Info"] ?:
	    hdrs[@"X-UniXNU-GSA-Client-Info"] ?: hdrs[@"X-MMe-Client-Info"];
	return ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) ? (NSString *)v : nil;
}

static NSString *
hakios_gsa_device_id(NSDictionary *hdrs)
{
	id v = hdrs[@"X-Redwood-GSA-Device-Id"] ?: hdrs[@"X-Hakios-GSA-Device-Id"] ?:
	    hdrs[@"X-UniXNU-GSA-Device-Id"] ?: hdrs[@"X-Mme-Device-Id"];
	return ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) ? (NSString *)v : nil;
}

static id
hakios_build_ak_anisette_data(NSDictionary *hdrs)
{
	if (hdrs == nil) return nil;
	Class cls = objc_getClass("AKAnisetteData");
	if (cls == Nil) return nil;
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	obj = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
	if (obj == nil) return nil;

	NSString *mid = hdrs[@"X-Apple-I-MD-M"];
	NSString *otp = hdrs[@"X-Apple-I-MD"];
	NSString *rinfoStr = [hdrs[@"X-Apple-I-MD-RINFO"] description];
	uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr.UTF8String);
	if ([obj respondsToSelector:sel_registerName("setMachineID:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName("setMachineID:"), mid);
	}
	if ([obj respondsToSelector:sel_registerName("setOneTimePassword:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName("setOneTimePassword:"), otp);
	}
	if ([obj respondsToSelector:sel_registerName("setRoutingInfo:")]) {
		((void (*)(id, SEL, uint64_t))objc_msgSend)(obj, sel_registerName("setRoutingInfo:"), rinfo);
	}
	return obj;
}

static bool
hakios_hdr_is_internal(const char *k)
{
	if (k == NULL) return true;
	return strncmp(k, "X-Hakios-", 9) == 0 ||
	       strncmp(k, "X-UniXNU-", 9) == 0 ||
	       strncmp(k, "X-Redwood-", 10) == 0;
}

static id
hakios_build_ak_attestation_data(NSDictionary *hdrs)
{
	if (hdrs == nil) return nil;
	Class cls = objc_getClass("AKAttestationData");
	if (cls == Nil) return nil;
	NSMutableDictionary *attDict = [NSMutableDictionary dictionaryWithCapacity:4];
	static NSString *const kAttKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU"
	};
	for (size_t i = 0; i < sizeof(kAttKeys) / sizeof(kAttKeys[0]); i++) {
		id v = hdrs[kAttKeys[i]];
		if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
			attDict[kAttKeys[i]] = v;
		}
	}
	if (attDict[@"X-Apple-I-MD"] == nil || attDict[@"X-Apple-I-MD-M"] == nil) return nil;
	id allocObj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	return allocObj != nil
	    ? ((id (*)(id, SEL, id))objc_msgSend)(allocObj, sel_registerName("initWithDictionary:"), attDict)
	    : nil;
}

static bool
hakios_baa_has_mid_otp(id obj)
{
	if (obj == nil) return false;
	SEL midSel = sel_registerName("machineID");
	SEL otpSel = sel_registerName("oneTimePassword");
	if (![obj respondsToSelector:midSel] || ![obj respondsToSelector:otpSel]) return false;
	id mid = ((id (*)(id, SEL))objc_msgSend)(obj, midSel);
	id otp = ((id (*)(id, SEL))objc_msgSend)(obj, otpSel);
	return [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0 &&
	       [otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0;
}

static void
hakios_baa_fill_from_hdrs(id baa, NSDictionary *hdrs)
{
	if (baa == nil || hdrs == nil) return;
	id midObj = hdrs[@"X-Apple-I-MD-M"];
	id otpObj = hdrs[@"X-Apple-I-MD"];
	if (![midObj isKindOfClass:[NSString class]] || [(NSString *)midObj length] == 0 ||
	    ![otpObj isKindOfClass:[NSString class]] || [(NSString *)otpObj length] == 0) {
		return;
	}
	NSString *rinfoStr = [hdrs[@"X-Apple-I-MD-RINFO"] description];
	uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);
	if ([baa respondsToSelector:sel_registerName("setMachineID:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setMachineID:"), midObj);
	}
	if ([baa respondsToSelector:sel_registerName("setOneTimePassword:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setOneTimePassword:"), otpObj);
	}
	if ([baa respondsToSelector:sel_registerName("setRoutingInfo:")]) {
		((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, sel_registerName("setRoutingInfo:"), rinfo);
	}
	if ([baa respondsToSelector:sel_registerName("setClientOrHostExcludesBAA:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(baa, sel_registerName("setClientOrHostExcludesBAA:"), YES);
	}
}

static id
hakios_build_ak_baa_attestation_data(NSDictionary *hdrs)
{
	id akd = hakios_build_ak_anisette_data(hdrs);
	if (akd == nil) return nil;
	Class cls = objc_getClass("AKBAAAttestationData");
	if (cls == Nil) return nil;
	id allocObj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	id baa = allocObj != nil ? ((id (*)(id, SEL))objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	if (baa == nil) return nil;
	SEL updSel = sel_registerName("updateFromAnisetteData:");
	if ([baa respondsToSelector:updSel]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, updSel, akd);
	} else {
		hakios_baa_fill_from_hdrs(baa, hdrs);
	}
	if ([baa respondsToSelector:sel_registerName("setClientOrHostExcludesBAA:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(baa, sel_registerName("setClientOrHostExcludesBAA:"), YES);
	}
	return baa;
}

static _Thread_local int t_in_baa_hook = 0;

static void (*orig_baa_update_from_anisette)(id, SEL, id);
static void
hook_baa_update_from_anisette(id self, SEL _cmd, id anisetteData)
{
	void (*fn)(id, SEL, id) = __atomic_load_n(&orig_baa_update_from_anisette, __ATOMIC_ACQUIRE);
	char url[256];
	if (t_in_baa_hook > 0 || !hakios_read_anisette_url(url, sizeof(url))) {
		if (fn != NULL) fn(self, _cmd, anisetteData);
		return;
	}
	t_in_baa_hook++;
	NSDictionary *hdrs = nil;
	id useData = anisetteData;
	if (!hakios_baa_has_mid_otp(useData)) {
		hdrs = hakios_fetch_anisette_headers();
		id made = hakios_build_ak_anisette_data(hdrs);
		if (made != nil) useData = made;
	}
	if (fn != NULL) fn(self, _cmd, useData);
	if (!hakios_baa_has_mid_otp(self)) {
		if (hdrs == nil) hdrs = hakios_fetch_anisette_headers();
		hakios_baa_fill_from_hdrs(self, hdrs);
	}
	t_in_baa_hook--;
}

static void (*orig_baa_encode_with_coder)(id, SEL, id);
static void
hook_baa_encode_with_coder(id self, SEL _cmd, id coder)
{
	void (*fn)(id, SEL, id) = __atomic_load_n(&orig_baa_encode_with_coder, __ATOMIC_ACQUIRE);
	char url[256];
	if (t_in_baa_hook == 0 && hakios_read_anisette_url(url, sizeof(url))) {
		t_in_baa_hook++;
		if (!hakios_baa_has_mid_otp(self)) {
			hakios_baa_fill_from_hdrs(self, hakios_fetch_anisette_headers());
		}
		t_in_baa_hook--;
	}
	if (fn != NULL) fn(self, _cmd, coder);
}

static NSDictionary *(*orig_baa_all_headers)(id, SEL);
static NSDictionary *
hook_baa_all_headers(id self, SEL _cmd)
{
	NSDictionary *(*fn)(id, SEL) = __atomic_load_n(&orig_baa_all_headers, __ATOMIC_ACQUIRE);
	char url[256];
	if (t_in_baa_hook > 0 || !hakios_read_anisette_url(url, sizeof(url))) {
		return fn != NULL ? fn(self, _cmd) : nil;
	}
	t_in_baa_hook++;
	NSDictionary *hdrs = nil;
	if (!hakios_baa_has_mid_otp(self)) {
		hdrs = hakios_fetch_anisette_headers();
		hakios_baa_fill_from_hdrs(self, hdrs);
	}
	NSDictionary *origDict = fn != NULL ? fn(self, _cmd) : nil;
	bool origIsDict = [origDict isKindOfClass:[NSDictionary class]];
	bool hasMd = origIsDict && [origDict[@"X-Apple-I-MD"] isKindOfClass:[NSString class]] &&
	             [(NSString *)origDict[@"X-Apple-I-MD"] length] > 0;
	bool hasMdm = origIsDict && [origDict[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] &&
	              [(NSString *)origDict[@"X-Apple-I-MD-M"] length] > 0;
	bool hasRinfo = origIsDict && origDict[@"X-Apple-I-MD-RINFO"] != nil;
	NSDictionary *result = origDict;
	if (!origIsDict || !hasMd || !hasMdm || !hasRinfo) {
		if (hdrs == nil) hdrs = hakios_fetch_anisette_headers();
		if (hdrs != nil) {
			NSMutableDictionary *merged = origIsDict
			    ? [NSMutableDictionary dictionaryWithDictionary:origDict]
			    : [NSMutableDictionary dictionaryWithCapacity:hdrs.count];
			for (NSString *k in hdrs) {
				if (![k isKindOfClass:[NSString class]] || hakios_hdr_is_internal(k.UTF8String)) continue;
				id v = hdrs[k];
				if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
					merged[k] = v;
				}
			}
			static int s_baa_hdr_logged = 0;
			if (__atomic_add_fetch(&s_baa_hdr_logged, 1, __ATOMIC_RELAXED) <= 4) {
				hakios_say("AKBAAAttestationData allHeaders merged (orig=%d)", origIsDict ? 1 : 0);
			}
			result = [merged copy];
		}
	}
	t_in_baa_hook--;
	return result;
}

static void
hakios_apply_gsa_identity_to_request(NSMutableURLRequest *req, bool include_md)
{
	if (req == nil || ![req isKindOfClass:[NSMutableURLRequest class]]) return;
	NSURL *url = req.URL;
	bool is_gsa = hakios_is_gsa_url(url);
	bool is_icloud = hakios_is_icloud_https_url(url);
	if (!is_gsa && !is_icloud) return;

	NSDictionary *hdrs = hakios_fetch_anisette_headers();
	if (hdrs == nil) return;

	NSString *mid = hdrs[@"X-Apple-I-MD-M"];
	NSString *otp = hdrs[@"X-Apple-I-MD"];
	NSString *lu = hdrs[@"X-Apple-I-MD-LU"];
	NSString *rinfo = [hdrs[@"X-Apple-I-MD-RINFO"] description];
	NSString *gsaClient = hakios_gsa_client_info(hdrs);
	NSString *gsaDevId = hakios_gsa_device_id(hdrs);

	if (include_md) {
		if (mid.length > 0) [req setValue:mid forHTTPHeaderField:@"X-Apple-I-MD-M"];
		if (otp.length > 0) [req setValue:otp forHTTPHeaderField:@"X-Apple-I-MD"];
		if (rinfo.length > 0) [req setValue:rinfo forHTTPHeaderField:@"X-Apple-I-MD-RINFO"];
	}
	if (lu.length > 0) {
		[req setValue:lu forHTTPHeaderField:@"X-Apple-I-MD-LU"];
	}
	if (gsaClient.length > 0) {
		[req setValue:gsaClient forHTTPHeaderField:@"X-MMe-Client-Info"];
	}
	if (gsaDevId.length > 0) {
		[req setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
		[req setValue:gsaDevId forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
		if (is_icloud) {
			[req setValue:gsaDevId forHTTPHeaderField:@"Device-UDID"];
			[req setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
			if ([req valueForHTTPHeaderField:@"X-Client-UDID"] != nil) {
				[req setValue:gsaDevId forHTTPHeaderField:@"X-Client-UDID"];
			}
		}
	}
}

/* --- AKNativeAnisetteService --- */

static void (*orig_nat_fetch_anisette)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_nat_fetch_anisette(id self, SEL _cmd, BOOL shouldProvision, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
			    __atomic_load_n(&orig_nat_fetch_anisette, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, shouldProvision, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
	    __atomic_load_n(&orig_nat_fetch_anisette, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, shouldProvision, completion);
}

static void (*orig_nat_prov)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_prov(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(hakios_fetch_anisette_headers() != nil ? YES : NO, nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_nat_prov, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_nat_sync)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_nat_sync(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		/* Never call /reprovision during sync: rotating MID mid-login breaks SRP/PET. */
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(YES, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_nat_sync, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, simData, completion);
}

static void (*orig_nat_erase)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_erase(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			(void)hakios_reprovision_anisette();
			cb(YES, nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_nat_erase, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static BOOL (*orig_nat_vm_baa_exempt)(id, SEL);
static BOOL
hook_nat_vm_baa_exempt(id self, SEL _cmd)
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) return YES;
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_nat_vm_baa_exempt, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static void (*orig_nat_legacy)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_legacy(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_nat_legacy, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, dsid, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_nat_legacy, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, dsid, completion);
}

static void (*orig_nat_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = hakios_build_ak_baa_attestation_data(hakios_fetch_anisette_headers());
			static int s_nat_att = 0;
			if (__atomic_add_fetch(&s_nat_att, 1, __ATOMIC_RELAXED) <= 6) {
				hakios_say("AKNativeAnisetteService fetchAttestationData -> baa=%d", baa != nil ? 1 : 0);
			}
			if (baa != nil) { cb(baa, nil); return; }
			void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_nat_att_req, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, reqData, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_nat_att_req, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, reqData, completion);
}

/* --- BAA Exemption (AKDevice + AKStrongDeviceIdentitySigner) --- */

static BOOL (*orig_ak_device_strong_id)(id, SEL);
static BOOL
hook_ak_device_strong_id(id self, SEL _cmd)
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) return NO;
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_ak_device_strong_id, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static void (*orig_ak_should_exclude_baa)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_ak_should_exclude_baa(id self, SEL _cmd, id procName, id hostName, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_ak_should_exclude_baa, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, procName, hostName, completion);
}

/* --- AKAnisetteProvisioningService (akd XPC delegate) --- */

static void (*orig_svc_fetch)(id, SEL, id, BOOL, void (^)(id, NSError *));
static void
hook_svc_fetch(id self, SEL _cmd, id ctx, BOOL prov, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, id, BOOL, void (^)(id, NSError *)) =
			    __atomic_load_n(&orig_svc_fetch, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, ctx, prov, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, BOOL, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_fetch, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, ctx, prov, completion);
}

static void (*orig_svc_fetch_dev)(id, SEL, BOOL, id, void (^)(id, NSError *));
static void
hook_svc_fetch_dev(id self, SEL _cmd, BOOL prov, id device, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, BOOL, id, void (^)(id, NSError *)) =
			    __atomic_load_n(&orig_svc_fetch_dev, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, prov, device, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, BOOL, id, void (^)(id, NSError *)) =
	    __atomic_load_n(&orig_svc_fetch_dev, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, prov, device, completion);
}

static void (*orig_svc_prov_ctx)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov_ctx(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(hakios_fetch_anisette_headers() != nil ? YES : NO, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_prov_ctx, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, ctx, completion);
}

static void (*orig_svc_prov_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov_dev(id self, SEL _cmd, id dev, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(hakios_fetch_anisette_headers() != nil ? YES : NO, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_prov_dev, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, dev, completion);
}

static void (*orig_svc_sync_ctx)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync_ctx(id self, SEL _cmd, id ctx, id simData, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(YES, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_sync_ctx, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, ctx, simData, completion);
}

static void (*orig_svc_sync_dev)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync_dev(id self, SEL _cmd, id simData, id dev, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(YES, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_sync_dev, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, simData, dev, completion);
}

static void (*orig_svc_erase_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_erase_dev(id self, SEL _cmd, id dev, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			(void)hakios_reprovision_anisette();
			cb(YES, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_svc_erase_dev, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, dev, completion);
}

static void (*orig_svc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_svc_reset_id(id self, SEL _cmd, void (^completion)(NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			(void)hakios_reprovision_anisette();
			cb(nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_svc_reset_id, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_svc_set_time_adj)(id, SEL, id, void (^)(uint64_t, NSError *));
static void
hook_svc_set_time_adj(id self, SEL _cmd, id serverTime, void (^completion)(uint64_t, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(uint64_t, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(1ULL, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(uint64_t, NSError *)) =
	    __atomic_load_n(&orig_svc_set_time_adj, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, serverTime, completion);
}

static void (*orig_svc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_svc_refresh_baa(id self, SEL _cmd, void (^completion)(NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_svc_refresh_baa, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_svc_legacy_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_dev(id self, SEL _cmd, id dsid, id device, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_legacy_dev, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, dsid, device, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_legacy_dev, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, dsid, device, completion);
}

static void (*orig_svc_legacy_ctx)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_ctx(id self, SEL _cmd, id ctx, id dsid, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_legacy_ctx, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, ctx, dsid, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_legacy_ctx, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, ctx, dsid, completion);
}

static void (*orig_svc_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_svc_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = hakios_build_ak_baa_attestation_data(hakios_fetch_anisette_headers());
			static int s_svc_att = 0;
			if (__atomic_add_fetch(&s_svc_att, 1, __ATOMIC_RELAXED) <= 6) {
				hakios_say("AKAnisetteProvisioningService attestationDataForRequestData -> baa=%d", baa != nil ? 1 : 0);
			}
			if (baa != nil) { cb(baa, nil); return; }
			void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_att_req, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, reqData, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_att_req, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, reqData, completion);
}

static uint32_t g_att_relay_log_cnt = 0u;
static void (*orig_svc_iatt_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_svc_iatt_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = hakios_build_ak_baa_attestation_data(hakios_fetch_anisette_headers());
			if (baa != nil) {
				if (__atomic_fetch_add(&g_att_relay_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
					hakios_say("AKAnisetteProvisioningService _attestation relay OK");
				}
				cb(baa, nil);
				return;
			}
			void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
			    __atomic_load_n(&orig_svc_iatt_req, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, reqData, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(id, NSError *)) =
	    __atomic_load_n(&orig_svc_iatt_req, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, reqData, completion);
}

static void (*orig_svc_att_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_att_dev(id self, SEL _cmd, id device, id req, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id att = hakios_build_ak_attestation_data(hakios_fetch_anisette_headers());
			static int s_svc_attd = 0;
			if (__atomic_add_fetch(&s_svc_attd, 1, __ATOMIC_RELAXED) <= 6) {
				hakios_say("AKAnisetteProvisioningService attestationDataForDevice -> att=%d", att != nil ? 1 : 0);
			}
			if (att != nil) { cb(att, nil); return; }
			void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_att_dev, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, device, req, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_svc_att_dev, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, device, req, completion);
}

/* --- AKAnisetteProvisioningController --- */

static id (*orig_apc_data_err)(id, SEL, NSError *__autoreleasing *);
static id
hook_apc_data_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) {
		id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
		if (data != nil) {
			if (error != NULL) *error = nil;
			return data;
		}
	}
	id (*fn)(id, SEL, NSError *__autoreleasing *) = __atomic_load_n(&orig_apc_data_err, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, error) : nil;
}

static void (*orig_apc_data_comp)(id, SEL, void (^)(id, NSError *));
static void
hook_apc_data_comp(id self, SEL _cmd, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_data_comp, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_data_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static id (*orig_apc_req_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_apc_req_err(id self, SEL _cmd, id req, NSError *__autoreleasing *error)
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) {
		id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
		if (data != nil) {
			if (error != NULL) *error = nil;
			return data;
		}
	}
	id (*fn)(id, SEL, id, NSError *__autoreleasing *) = __atomic_load_n(&orig_apc_req_err, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, req, error) : nil;
}

static void (*orig_apc_req_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_req_comp(id self, SEL _cmd, id req, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_req_comp, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, req, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_req_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, req, completion);
}

static id (*orig_apc_fetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_fetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) {
		id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
		if (data != nil) {
			if (error != NULL) *error = nil;
			return data;
		}
	}
	id (*fn)(id, SEL, BOOL, NSError *__autoreleasing *) = __atomic_load_n(&orig_apc_fetch_err, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_fetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_fetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
			    __atomic_load_n(&orig_apc_fetch_comp, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, prov, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_fetch_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, prov, completion);
}

static void (*orig_apc_set_time_adj)(id, SEL, id, void (^)(NSError *));
static void
hook_apc_set_time_adj(id self, SEL _cmd, id serverTime, void (^completion)(NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(NSError *)) = __atomic_load_n(&orig_apc_set_time_adj, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, serverTime, completion);
}

static id (*orig_apc_ifetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_ifetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) {
		id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
		if (data != nil) {
			if (error != NULL) *error = nil;
			return data;
		}
	}
	id (*fn)(id, SEL, BOOL, NSError *__autoreleasing *) = __atomic_load_n(&orig_apc_ifetch_err, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_ifetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_ifetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) =
			    __atomic_load_n(&orig_apc_ifetch_comp, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, prov, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, BOOL, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_ifetch_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, prov, completion);
}

static void (*orig_apc_legacy_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_legacy_comp(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id data = hakios_build_ak_anisette_data(hakios_fetch_anisette_headers());
			if (data != nil) { cb(data, nil); return; }
			void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_legacy_comp, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, dsid, cb);
			else cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(id, NSError *)) = __atomic_load_n(&orig_apc_legacy_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, dsid, completion);
}

static void (*orig_apc_sync_comp)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_apc_sync_comp(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(YES, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_apc_sync_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, simData, completion);
}

static void (*orig_apc_erase_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_erase_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			(void)hakios_reprovision_anisette();
			cb(YES, nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_apc_erase_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_apc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_apc_reset_id(id self, SEL _cmd, void (^completion)(NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			(void)hakios_reprovision_anisette();
			cb(nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_apc_reset_id, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_apc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_apc_refresh_baa(id self, SEL _cmd, void (^completion)(NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(NSError *)) = __atomic_load_n(&orig_apc_refresh_baa, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

static void (*orig_apc_prov_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_prov_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	char url[256];
	if (completion != nil && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(hakios_fetch_anisette_headers() != nil ? YES : NO, nil);
		});
		return;
	}
	void (*fn)(id, SEL, void (^)(BOOL, NSError *)) = __atomic_load_n(&orig_apc_prov_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, completion);
}

/* --- AKAppleIDPushHelperService (akd APNs fast-nil, cmd=100 guard, optional token file) --- */

static NSData *(*orig_ak_public_aps_token)(id, SEL);
static _Thread_local int t_in_ak_aps_probe = 0;

static NSData *
hook_ak_public_aps_token(id self, SEL _cmd)
{
	NSData *(*fn)(id, SEL) = __atomic_load_n(&orig_ak_public_aps_token, __ATOMIC_ACQUIRE);
	if (g_disabled || !g_icloud_on || t_in_ak_aps_probe > 0 || self == nil) {
		return fn != NULL ? fn(self, _cmd) : nil;
	}
	Class cls = object_getClass(self);
	Ivar q_ivar = cls != Nil ? class_getInstanceVariable(cls, "_pushServiceQueue") : NULL;
	Ivar conn_ivar = cls != Nil ? class_getInstanceVariable(cls, "_apsConnection") : NULL;
	if (q_ivar == NULL || conn_ivar == NULL || ivar_getOffset(q_ivar) <= 0 || ivar_getOffset(conn_ivar) <= 0) {
		return fn != NULL ? fn(self, _cmd) : nil;
	}
	id q_obj = object_getIvar(self, q_ivar);
	if (q_obj == nil) return fn != NULL ? fn(self, _cmd) : nil;

	dispatch_queue_t q = (dispatch_queue_t)q_obj;
	__block bool has_conn = false;
	__block bool has_tok = false;
	SEL pub_sel = sel_registerName("publicToken");

	t_in_ak_aps_probe++;
	const char *cur_lbl = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
	const char *q_lbl = dispatch_queue_get_label(q);
	if (cur_lbl != NULL && q_lbl != NULL && q_lbl[0] != '\0' && strcmp(cur_lbl, q_lbl) == 0) {
		id conn = object_getIvar(self, conn_ivar);
		has_conn = (conn != nil);
		if (conn != nil && [conn respondsToSelector:pub_sel]) {
			has_tok = (((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel) != nil);
		}
	} else {
		dispatch_sync(q, ^{
			id conn = object_getIvar(self, conn_ivar);
			has_conn = (conn != nil);
			if (conn != nil && [conn respondsToSelector:pub_sel]) {
				has_tok = (((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel) != nil);
			}
		});
	}
	t_in_ak_aps_probe--;

	if (has_conn && !has_tok) {
		return nil;
	}
	return fn != NULL ? fn(self, _cmd) : nil;
}

static BOOL (*orig_ak_should_process_push)(id, SEL, id, id);
static BOOL
hook_ak_should_process_push(id self, SEL _cmd, id message, id account)
{
	if (g_is_akd && g_icloud_on && !g_disabled && message != nil) {
		SEL cmd_sel = sel_registerName("command");
		if ([message respondsToSelector:cmd_sel]) {
			NSUInteger cmd = ((NSUInteger (*)(id, SEL))objc_msgSend)(message, cmd_sel);
			/* Suppress ONLY cmd=100 (AKPushMessageCommandShowLoginCode) which calls non-SEP adid. */
			if (cmd == 100u) {
				hakios_say("suppressed 2FA login-code push cmd=100");
				return NO;
			}
		}
	}
	BOOL (*fn)(id, SEL, id, id) = __atomic_load_n(&orig_ak_should_process_push, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, message, account) : NO;
}

static pthread_mutex_t g_apns_tok_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_apns_tok_checked_ms = 0LL;
static char g_apns_tok_cached[HAKIOS_APNS_TOKEN_MAX_HEX + 1u] = "";

static bool
hakios_read_apns_token_file(char *out, size_t cap)
{
	int64_t now = hakios_monotonic_ms();
	pthread_mutex_lock(&g_apns_tok_mu);
	if (g_apns_tok_checked_ms != 0LL && (now - g_apns_tok_checked_ms) < HAKIOS_AUTH_RETRY_TTL_MS) {
		bool ok = (g_apns_tok_cached[0] != '\0');
		if (ok && out != NULL && cap > 0u) strlcpy(out, g_apns_tok_cached, cap);
		pthread_mutex_unlock(&g_apns_tok_mu);
		return ok;
	}
	pthread_mutex_unlock(&g_apns_tok_mu);

	char tok[HAKIOS_APNS_TOKEN_MAX_HEX + 1u];
	tok[0] = '\0';
	int fd = hakios_open_retry(HAKIOS_AUTH_APNS_TOKEN_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
		    (st.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
		    st.st_size >= (off_t)HAKIOS_APNS_TOKEN_MIN_HEX && st.st_size <= HAKIOS_APNS_TOKEN_MAX_BYTES) {
			char raw[257];
			ssize_t n = read(fd, raw, 256);
			if (n > 0) {
				raw[n] = '\0';
				(void)hakios_apns_parse_token_hex(raw, tok, sizeof(tok));
			}
		}
		close(fd);
	}

	pthread_mutex_lock(&g_apns_tok_mu);
	strlcpy(g_apns_tok_cached, tok, sizeof(g_apns_tok_cached));
	g_apns_tok_checked_ms = now;
	bool ok = (g_apns_tok_cached[0] != '\0');
	if (ok && out != NULL && cap > 0u) strlcpy(out, g_apns_tok_cached, cap);
	pthread_mutex_unlock(&g_apns_tok_mu);
	return ok;
}

static NSString *(*orig_ak_public_aps_token_string)(id, SEL);
static NSString *
hook_ak_public_aps_token_string(id self, SEL _cmd)
{
	if (!g_disabled && g_icloud_on) {
		char tok[HAKIOS_APNS_TOKEN_MAX_HEX + 1u];
		if (hakios_read_apns_token_file(tok, sizeof(tok))) {
			NSString *nsTok = [NSString stringWithUTF8String:tok];
			if (nsTok.length >= HAKIOS_APNS_TOKEN_MIN_HEX) {
				return nsTok;
			}
		}
	}
	NSString *(*fn)(id, SEL) = __atomic_load_n(&orig_ak_public_aps_token_string, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : nil;
}

/* --- AIASSession GSA 4-tuple & Request.cpd alignment (akd only) --- */

static id (*orig_aias_req_with_url)(id, SEL, id, id, id, id, id, id, id, id);
static _Thread_local int t_in_aias_hook = 0;

static id
hook_aias_request_with_url(id self, SEL _cmd, id url, id data, id clientInfo,
                           id proxiedClientInfo, id companionClientInfo,
                           id teamId, id clientId, id additionalHeaders)
{
	id (*fn)(id, SEL, id, id, id, id, id, id, id, id) =
	    __atomic_load_n(&orig_aias_req_with_url, __ATOMIC_ACQUIRE);
	id effData = data;
	id effClientInfo = clientInfo;
	id effAddHdrs = additionalHeaders;

	if (t_in_aias_hook == 0 && g_is_akd && g_icloud_on && !g_disabled &&
	    [url isKindOfClass:[NSURL class]]) {
		NSURL *u = (NSURL *)url;
		bool is_gsa = hakios_is_gsa_url(u);
		const char *opCstr = "none";
		if ([data isKindOfClass:[NSDictionary class]]) {
			id oObj = [(NSDictionary *)data objectForKey:@"o"];
			if ([oObj isKindOfClass:[NSString class]] && [(NSString *)oObj UTF8String] != NULL) {
				opCstr = [(NSString *)oObj UTF8String];
			}
		}
		static int s_gsa_seen = 0;
		if (__atomic_add_fetch(&s_gsa_seen, 1, __ATOMIC_RELAXED) <= 12) {
			hakios_say("AIASSession %s%s (gsa=%d op=%.24s)",
			    u.host.UTF8String ?: "?", u.path.UTF8String ?: "", is_gsa ? 1 : 0, opCstr);
		}
		if (is_gsa) {
			t_in_aias_hook++;
		NSDictionary *hdrs = hakios_fetch_anisette_headers();
		NSString *gsaCi = hakios_gsa_client_info(hdrs);
		NSString *gsaDevId = hakios_gsa_device_id(hdrs);
		if (gsaCi != nil && gsaDevId != nil) {
			effClientInfo = gsaCi;
			NSMutableDictionary *mHdrs = [additionalHeaders isKindOfClass:[NSDictionary class]]
			    ? [(NSDictionary *)additionalHeaders mutableCopy]
			    : [NSMutableDictionary dictionaryWithCapacity:8];
			hakios_dict_set_ci(mHdrs, @"X-MMe-Client-Info", gsaCi);
			hakios_dict_set_ci(mHdrs, @"X-Mme-Device-Id", gsaDevId);
			if (mHdrs[@"X-Apple-I-Provisioning-Device-Id"] != nil) {
				hakios_dict_set_ci(mHdrs, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
			}
			static NSString *const kAniKeys[] = {
				@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
			};
			for (size_t i = 0; i < sizeof(kAniKeys) / sizeof(kAniKeys[0]); i++) {
				id v = hdrs[kAniKeys[i]];
				if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
					hakios_dict_set_ci(mHdrs, kAniKeys[i], v);
				}
			}
			effAddHdrs = [mHdrs copy];

			if ([data isKindOfClass:[NSDictionary class]]) {
				NSDictionary *dataDict = (NSDictionary *)data;
				id cpdObj = dataDict[@"cpd"];
				if ([cpdObj isKindOfClass:[NSDictionary class]]) {
					NSMutableDictionary *mData = [dataDict mutableCopy];
					NSMutableDictionary *mCpd = [(NSDictionary *)cpdObj mutableCopy];
					hakios_dict_set_ci(mCpd, @"X-Mme-Device-Id", gsaDevId);
					if (mCpd[@"X-MMe-Client-Info"] != nil) {
						hakios_dict_set_ci(mCpd, @"X-MMe-Client-Info", gsaCi);
					}
					if (mCpd[@"X-Apple-I-Provisioning-Device-Id"] != nil) {
						hakios_dict_set_ci(mCpd, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
					}
					for (size_t i = 0; i < sizeof(kAniKeys) / sizeof(kAniKeys[0]); i++) {
						NSString *k = kAniKeys[i];
						id v = hdrs[k];
						if (![v isKindOfClass:[NSString class]] || [(NSString *)v length] == 0) continue;
						if ([k isEqualToString:@"X-Apple-I-MD-RINFO"] && [mCpd[k] isKindOfClass:[NSNumber class]]) {
							uint64_t rv = rw_anisette_parse_rinfo([(NSString *)v UTF8String]);
							hakios_dict_set_ci(mCpd, k, @(rv));
						} else {
							hakios_dict_set_ci(mCpd, k, v);
						}
					}
					mData[@"cpd"] = [mCpd copy];
					effData = [mData copy];
				}
			}
		}
			t_in_aias_hook--;
		}
	}

	return fn != NULL
	    ? fn(self, _cmd, url, effData, effClientInfo, proxiedClientInfo,
	         companionClientInfo, teamId, clientId, effAddHdrs)
	    : nil;
}

/* ============================================================================
 * Module 3: Optional Loopback Mac NAC Signer Bridge (AAAbsintheSigner)
 *   Default OFF unless root-owned /private/var/db/hakios-auth/nac_signer.conf
 *   configures 127.0.0.1:<port> + nonce (matching tools/apple-auth/macos_nac_relay.m).
 * ============================================================================ */

static pthread_mutex_t g_nac_conf_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_nac_conf_cached_ms = 0LL;
static hakios_nac_signer_conf_t g_nac_conf_cache;
static pthread_mutex_t g_nac_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_nac_cb_open_until_ms = 0LL;
static uint32_t g_nac_cb_fails = 0u;
static uint64_t g_nac_req_seq = 0ULL;
static pthread_mutex_t g_nac_local_health_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_nac_local_health_cached_ms = 0LL;
static bool g_nac_local_health_ready = false;

static bool hakios_nac_local_allowed(bool relay_configured);
static NSData *hakios_nac_sign_authkit(NSData *body);

static void
hakios_read_cached_nac_conf(hakios_nac_signer_conf_t *out)
{
	if (out == NULL) return;
	memset(out, 0, sizeof(*out));
	int64_t now = hakios_monotonic_ms();
	pthread_mutex_lock(&g_nac_conf_mu);
	if (g_nac_conf_cached_ms != 0LL && (now - g_nac_conf_cached_ms) < HAKIOS_NAC_CONF_CACHE_MS) {
		*out = g_nac_conf_cache;
		pthread_mutex_unlock(&g_nac_conf_mu);
		return;
	}
	pthread_mutex_unlock(&g_nac_conf_mu);

	hakios_nac_signer_conf_t parsed;
	memset(&parsed, 0, sizeof(parsed));
	int fd = hakios_open_retry(HAKIOS_AUTH_NAC_CONF_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 &&
		    hakios_nac_conf_validate_stat((uint32_t)st.st_mode, (uint32_t)st.st_uid, (int64_t)st.st_size)) {
			char raw[HAKIOS_NAC_CONF_MAX_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, raw, (size_t)HAKIOS_NAC_CONF_MAX_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				raw[n] = '\0';
				(void)hakios_nac_signer_parse_conf(raw, (size_t)n, &parsed);
			}
		}
		close(fd);
	}

	pthread_mutex_lock(&g_nac_conf_mu);
	g_nac_conf_cached_ms = now;
	g_nac_conf_cache = parsed;
	*out = parsed;
	pthread_mutex_unlock(&g_nac_conf_mu);
}

static bool
hakios_nac_cb_is_open(void)
{
	int64_t now = hakios_monotonic_ms();
	pthread_mutex_lock(&g_nac_cb_mu);
	bool open = (g_nac_cb_open_until_ms > now);
	pthread_mutex_unlock(&g_nac_cb_mu);
	return open;
}

static void
hakios_nac_cb_ok(void)
{
	pthread_mutex_lock(&g_nac_cb_mu);
	g_nac_cb_fails = 0u;
	g_nac_cb_open_until_ms = 0LL;
	pthread_mutex_unlock(&g_nac_cb_mu);
}

static void
hakios_nac_cb_fail(void)
{
	int64_t now = hakios_monotonic_ms();
	pthread_mutex_lock(&g_nac_cb_mu);
	g_nac_cb_fails++;
	int64_t backoff = (g_nac_cb_fails >= 3u) ? 15000LL : 2000LL;
	g_nac_cb_open_until_ms = now + backoff;
	pthread_mutex_unlock(&g_nac_cb_mu);
}

static bool
hakios_nac_read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nr = read(fd, p + off, len - off);
		if (nr < 0 && errno == EINTR) continue;
		if (nr <= 0) return false;
		off += (size_t)nr;
	}
	return true;
}

static bool
hakios_nac_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, p + off, len - off);
		if (nw < 0 && errno == EINTR) continue;
		if (nw <= 0) return false;
		off += (size_t)nw;
	}
	return true;
}

/* Minimal HTTP/1.1 client for the optional unified daemon on 127.0.0.1:8099.
 * The daemon closes every response; no chunked decoding, redirects, DNS, proxies, or NSURLSession recursion. */
static NSData *
hakios_nac_local_http(const char *method, const char *path, NSData *body, int timeout_ms,
    long *status_out, uint16_t port)
{
	if (status_out != NULL) *status_out = 0L;
	if (method == NULL || path == NULL || timeout_ms <= 0 ||
	    body.length > HAKIOS_NAC_MAX_BODY_BYTES) return nil;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return nil;
	hakios_configure_loopback_socket(fd, timeout_ms < 2000 ? timeout_ms : 2000, timeout_ms);
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int rc;
	do { rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr)); } while (rc < 0 && errno == EINTR);
	if (rc != 0) { close(fd); return nil; }

	NSString *head = [NSString stringWithFormat:
	    @"%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAccept: application/json\r\n"
	    @"Connection: close\r\nContent-Type: application/octet-stream\r\nContent-Length: %lu\r\n\r\n",
	    method, path, (unsigned)port, (unsigned long)body.length];
	NSMutableData *request = [[head dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
	if (request == nil) { close(fd); return nil; }
	if (body.length > 0u) [request appendData:body];
	if (!hakios_nac_write_all(fd, request.bytes, request.length)) { close(fd); return nil; }

	NSMutableData *response = [NSMutableData dataWithCapacity:1024u];
	uint8_t chunk[8192];
	const size_t max_response = 128u * 1024u;
	for (;;) {
		ssize_t nr = read(fd, chunk, sizeof(chunk));
		if (nr < 0 && errno == EINTR) continue;
		if (nr < 0) { close(fd); return nil; }
		if (nr == 0) break;
		if (response.length + (NSUInteger)nr > max_response) { close(fd); return nil; }
		[response appendBytes:chunk length:(NSUInteger)nr];
	}
	close(fd);
	NSUInteger raw_len = response.length;
	const uint8_t zero = 0;
	[response appendBytes:&zero length:1u];
	const char *wire = (const char *)response.bytes;
	long status = 0L;
	if (raw_len < 12u || sscanf(wire, "HTTP/%*s %ld", &status) != 1) return nil;
	if (status_out != NULL) *status_out = status;
	const uint8_t *bytes = (const uint8_t *)response.bytes;
	for (NSUInteger i = 0u; i + 3u < raw_len; ++i) {
		if (bytes[i] == '\r' && bytes[i + 1u] == '\n' && bytes[i + 2u] == '\r' && bytes[i + 3u] == '\n') {
			NSUInteger start = i + 4u;
			return [NSData dataWithBytes:bytes + start length:raw_len - start];
		}
	}
	return nil;
}

static bool
hakios_nac_local_allowed(bool relay_configured)
{
	if (relay_configured || (!g_nac_local_on && !g_auth_master_on)) return false;
	bool health_ready = false;
	if (g_nac_local_on) return rw_nac_local_route_allowed(relay_configured, true, g_auth_master_on, false);
	int64_t now = hakios_monotonic_ms();
	pthread_mutex_lock(&g_nac_local_health_mu);
	if (g_nac_local_health_cached_ms != 0LL && now >= g_nac_local_health_cached_ms &&
	    now - g_nac_local_health_cached_ms < 5000LL) {
		health_ready = g_nac_local_health_ready;
		pthread_mutex_unlock(&g_nac_local_health_mu);
		return rw_nac_local_route_allowed(relay_configured, false, g_auth_master_on, health_ready);
	}
	pthread_mutex_unlock(&g_nac_local_health_mu);
	long status = 0L;
	(void)hakios_nac_local_http("GET", "/absinthe-healthz", nil, 250, &status, 8099);
	health_ready = (status == 200L);
	pthread_mutex_lock(&g_nac_local_health_mu);
	g_nac_local_health_cached_ms = now;
	g_nac_local_health_ready = health_ready;
	pthread_mutex_unlock(&g_nac_local_health_mu);
	return rw_nac_local_route_allowed(relay_configured, false, g_auth_master_on, health_ready);
}

static NSData *
hakios_nac_bridge_sign(const hakios_nac_signer_conf_t *conf, NSData *body)
{
	if (conf == NULL || !conf->bridge_enabled || conf->port == 0u || conf->nonce[0] == '\0' ||
	    body == nil || body.length == 0u || body.length > HAKIOS_NAC_MAX_BODY_BYTES) {
		return nil;
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return nil;
	hakios_configure_loopback_socket(fd, 2000, 8000);

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(conf->port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc;
	do { rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr)); } while (rc < 0 && errno == EINTR);
	if (rc != 0) { close(fd); return nil; }
	hakios_set_sock_timeout_ms(fd, SO_SNDTIMEO, 4000);
	hakios_set_sock_timeout_ms(fd, SO_RCVTIMEO, 8000);

	uint64_t req_id = __atomic_add_fetch(&g_nac_req_seq, 1ULL, __ATOMIC_RELAXED);
	NSString *nonceStr = [NSString stringWithUTF8String:conf->nonce];
	NSString *bodyEnc = [body base64EncodedStringWithOptions:0];
	if (nonceStr == nil || bodyEnc == nil) { close(fd); return nil; }

	NSDictionary *reqObj = @{
		@"op": @"nac-sign",
		@"nonce": nonceStr,
		@"request": @(req_id),
		@"body": bodyEnc,
	};
	NSData *wireReq = [NSJSONSerialization dataWithJSONObject:reqObj options:0 error:nil];
	if (wireReq == nil || wireReq.length == 0u || wireReq.length > 1500000u) {
		close(fd);
		return nil;
	}
	uint32_t reqLenNet = htonl((uint32_t)wireReq.length);
	if (!hakios_nac_write_all(fd, &reqLenNet, sizeof(reqLenNet)) ||
	    !hakios_nac_write_all(fd, wireReq.bytes, wireReq.length)) {
		close(fd);
		return nil;
	}

	uint32_t repLenNet = 0u;
	if (!hakios_nac_read_all(fd, &repLenNet, sizeof(repLenNet))) { close(fd); return nil; }
	uint32_t repLen = ntohl(repLenNet);
	if (repLen == 0u || repLen > HAKIOS_NAC_MAX_REPLY_BYTES) { close(fd); return nil; }

	NSMutableData *wireRep = [NSMutableData dataWithLength:repLen];
	if (wireRep == nil || !hakios_nac_read_all(fd, wireRep.mutableBytes, repLen)) {
		close(fd);
		return nil;
	}
	close(fd);

	id parsed = [NSJSONSerialization JSONObjectWithData:wireRep options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *rep = (NSDictionary *)parsed;
	if (![rep[@"nonce"] isKindOfClass:[NSString class]] || ![(NSString *)rep[@"nonce"] isEqualToString:nonceStr] ||
	    ![rep[@"request"] isKindOfClass:[NSNumber class]] || [(NSNumber *)rep[@"request"] unsignedLongLongValue] != req_id ||
	    ![rep[@"signature"] isKindOfClass:[NSString class]] || [(NSString *)rep[@"signature"] length] == 0u) {
		return nil;
	}
	NSData *outSig = [[NSData alloc] initWithBase64EncodedString:(NSString *)rep[@"signature"] options:0];
	if (outSig == nil || outSig.length == 0u || outSig.length > 16384u) return nil;
	return outSig;
}

static void (*orig_aa_absinthe_signer_sig)(id, SEL, NSData *, void (^)(NSData *, NSError *));
static void
hook_aa_absinthe_signer_sig(id self, SEL _cmd, NSData *data, void (^completion)(NSData *, NSError *))
{
	void (*orig_fn)(id, SEL, NSData *, void (^)(NSData *, NSError *)) =
	    __atomic_load_n(&orig_aa_absinthe_signer_sig, __ATOMIC_ACQUIRE);
	hakios_nac_signer_conf_t conf;
	hakios_read_cached_nac_conf(&conf);
	size_t in_len = [data isKindOfClass:[NSData class]] ? (size_t)data.length : 0u;
	bool local = hakios_nac_local_allowed(conf.bridge_enabled);
	static int s_nac_seen = 0;
	if (__atomic_add_fetch(&s_nac_seen, 1, __ATOMIC_RELAXED) <= 5) {
		hakios_say("AAAbsintheSigner requested (%zu B, relay=%d local=%d)",
		    in_len, conf.bridge_enabled ? 1 : 0, local ? 1 : 0);
	}

	if ((conf.bridge_enabled || local) && completion != nil &&
	    [data isKindOfClass:[NSData class]] && in_len > 0u && in_len <= HAKIOS_NAC_MAX_BODY_BYTES &&
	    !hakios_nac_cb_is_open()) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		NSData *bodyCopy = [data copy];
		bool diag = conf.diag_enabled;
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			@autoreleasepool {
				NSData *outSig = hakios_nac_sign_authkit(bodyCopy);
				if (diag) {
					hakios_say("NAC sign %s (in=%zuB sig=%luB)", outSig != nil ? "OK" : "unavailable",
					    in_len, (unsigned long)outSig.length);
				}
				cb(outSig, nil);
			}
		});
		return;
	}

	/* In ind (and other NAC-scoped daemons without a bridge), avoid -42184 local NAC failures. */
	char ani_url[256];
	if (completion != nil && strcmp(g_proc, "ind") == 0 && hakios_read_anisette_url(ani_url, sizeof(ani_url))) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}

	if (orig_fn != NULL && completion != nil) {
		void (^orig_cb)(NSData *, NSError *) = [completion copy];
		orig_fn(self, _cmd, data, ^(NSData *sigOut, NSError *errOut) {
			static int s_nac_done = 0;
			if (__atomic_add_fetch(&s_nac_done, 1, __ATOMIC_RELAXED) <= 6) {
				const char *edom = (errOut != nil && errOut.domain != nil && errOut.domain.UTF8String != NULL)
				    ? errOut.domain.UTF8String : "none";
				hakios_say("AAAbsintheSigner orig done (in=%zuB sig=%luB err=%s:%ld)",
				    in_len,
				    [sigOut isKindOfClass:[NSData class]] ? (unsigned long)sigOut.length : 0UL,
				    edom, errOut != nil ? (long)errOut.code : 0L);
			}
			orig_cb(sigOut, errOut);
		});
		return;
	}

	if (orig_fn != NULL) {
		orig_fn(self, _cmd, data, completion);
	}
}

static void (*orig_aa_login_acct_parse)(id, SEL, NSInteger, id);
static void
hook_aa_login_acct_parse(id self, SEL _cmd, NSInteger httpStatus, id responseBody)
{
	void (*fn)(id, SEL, NSInteger, id) = __atomic_load_n(&orig_aa_login_acct_parse, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, httpStatus, responseBody);
	long plistSt = -9999L;
	if ([responseBody isKindOfClass:[NSDictionary class]]) {
		NSDictionary *rb = (NSDictionary *)responseBody;
		id st = rb[@"status"] ?: rb[@"errorCode"] ?: rb[@"error"];
		if ([st respondsToSelector:@selector(integerValue)]) {
			plistSt = (long)[st integerValue];
		}
	}
	static int s_aa_parse = 0;
	if (__atomic_add_fetch(&s_aa_parse, 1, __ATOMIC_RELAXED) <= 8) {
		hakios_say("AALoginAccountResponse http=%ld status=%ld", (long)httpStatus, plistSt);
	}
}

/* --- AuthKit & AppleAccount Request Alignment (strictly GSA & HTTPS *.icloud.com) --- */

static void (*orig_ak_sign_request)(id, SEL, NSMutableURLRequest *);
static void
hook_ak_sign_request(id self, SEL _cmd, NSMutableURLRequest *req)
{
	void (*fn)(id, SEL, NSMutableURLRequest *) = __atomic_load_n(&orig_ak_sign_request, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, req);
	hakios_apply_gsa_identity_to_request(req, true);
}

static void (*orig_ak_add_ani_hdrs)(id, SEL);
static void
hook_ak_add_ani_hdrs(id self, SEL _cmd)
{
	void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_ani_hdrs, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		hakios_apply_gsa_identity_to_request((NSMutableURLRequest *)self, true);
	}
}

static void (*orig_ak_add_att_hdrs)(id, SEL);
static void
hook_ak_add_att_hdrs(id self, SEL _cmd)
{
	void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_att_hdrs, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		hakios_apply_gsa_identity_to_request((NSMutableURLRequest *)self, true);
	}
}

static void (*orig_ak_add_client_info_hdr)(id, SEL);
static void
hook_ak_add_client_info_hdr(id self, SEL _cmd)
{
	void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_client_info_hdr, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		hakios_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
	}
}

static void (*orig_ak_add_dev_udid_hdr)(id, SEL);
static void
hook_ak_add_dev_udid_hdr(id self, SEL _cmd)
{
	void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_dev_udid_hdr, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		hakios_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
	}
}

static void (*orig_ak_add_prov_udid_hdr)(id, SEL);
static void
hook_ak_add_prov_udid_hdr(id self, SEL _cmd)
{
	void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_prov_udid_hdr, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		hakios_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
	}
}

static void (*orig_aa_add_devid_hdr)(id, SEL);
static void
hook_aa_add_devid_hdr(id self, SEL _cmd)
{
	void (*fn)(id, SEL) = __atomic_load_n(&orig_aa_add_devid_hdr, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		hakios_apply_gsa_identity_to_request((NSMutableURLRequest *)self, false);
	}
}

static NSDictionary *(*orig_aa_dev_prov_info)(id, SEL);
static NSDictionary *
hook_aa_dev_prov_info(id self, SEL _cmd)
{
	char url[256];
	if (hakios_read_anisette_url(url, sizeof(url))) {
		NSDictionary *hdrs = hakios_fetch_anisette_headers();
		NSString *mid = [hdrs[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD-M"] : nil;
		NSString *otp = [hdrs[@"X-Apple-I-MD"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD"] : nil;
		if (mid.length > 0 && otp.length > 0) {
			return @{ @"mid_data": mid, @"otp_data": otp };
		}
	}
	NSDictionary *(*fn)(id, SEL) = __atomic_load_n(&orig_aa_dev_prov_info, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : nil;
}

static bool
hakios_nac_bridge_is_configured(void)
{
	if (!hakios_proc_wants_nac_hooks(g_proc)) return false;
	hakios_nac_signer_conf_t conf;
	hakios_read_cached_nac_conf(&conf);
	return conf.bridge_enabled || hakios_nac_local_allowed(conf.bridge_enabled);
}

static void (*orig_aa_absinthe_flow)(id, SEL, id, id, void (^)(NSDictionary *, NSError *));
static void
hook_aa_absinthe_flow(id self, SEL _cmd, id data, id flowID, void (^completion)(NSDictionary *, NSError *))
{
	char url[256];
	if (completion != nil && !hakios_nac_bridge_is_configured() && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(NSDictionary *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, id, void (^)(NSDictionary *, NSError *)) =
	    __atomic_load_n(&orig_aa_absinthe_flow, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, data, flowID, completion);
}

static void (*orig_aa_absinthe_noflow)(id, SEL, id, void (^)(NSDictionary *, NSError *));
static void
hook_aa_absinthe_noflow(id self, SEL _cmd, id data, void (^completion)(NSDictionary *, NSError *))
{
	char url[256];
	if (completion != nil && !hakios_nac_bridge_is_configured() && hakios_read_anisette_url(url, sizeof(url))) {
		void (^cb)(NSDictionary *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}
	void (*fn)(id, SEL, id, void (^)(NSDictionary *, NSError *)) =
	    __atomic_load_n(&orig_aa_absinthe_noflow, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, data, completion);
}

static id
hakios_align_aa_url_request_obj(id reqObj, bool include_aa_md)
{
	if (reqObj == nil || ![reqObj isKindOfClass:[NSURLRequest class]]) return reqObj;
	NSURL *url = ((NSURLRequest *)reqObj).URL;
	if (!hakios_is_icloud_https_url(url)) return reqObj;

	NSMutableURLRequest *mreq = [reqObj isKindOfClass:[NSMutableURLRequest class]]
	    ? (NSMutableURLRequest *)reqObj
	    : [(NSURLRequest *)reqObj mutableCopy];
	if (mreq == nil) return reqObj;

	hakios_apply_gsa_identity_to_request(mreq, false);
	if (include_aa_md) {
		NSDictionary *hdrs = hakios_fetch_anisette_headers();
		NSString *mid = hdrs[@"X-Apple-I-MD-M"];
		NSString *otp = hdrs[@"X-Apple-I-MD"];
		if ([mid isKindOfClass:[NSString class]] && mid.length > 0 &&
		    [otp isKindOfClass:[NSString class]] && otp.length > 0) {
			[mreq setValue:otp forHTTPHeaderField:@"X-Apple-MD"];
			[mreq setValue:mid forHTTPHeaderField:@"X-Apple-MD-M"];
		}
	}
	return mreq;
}

static id (*orig_aa_base_req)(id, SEL);
static id
hook_aa_base_req(id self, SEL _cmd)
{
	id (*fn)(id, SEL) = __atomic_load_n(&orig_aa_base_req, __ATOMIC_ACQUIRE);
	return hakios_align_aa_url_request_obj(fn != NULL ? fn(self, _cmd) : nil, false);
}

static id (*orig_aa_login_delegates_req)(id, SEL);
static id
hook_aa_login_delegates_req(id self, SEL _cmd)
{
	id (*fn)(id, SEL) = __atomic_load_n(&orig_aa_login_delegates_req, __ATOMIC_ACQUIRE);
	return hakios_align_aa_url_request_obj(fn != NULL ? fn(self, _cmd) : nil, true);
}

static id (*orig_aa_login_acct_req)(id, SEL);
static id
hook_aa_login_acct_req(id self, SEL _cmd)
{
	id (*fn)(id, SEL) = __atomic_load_n(&orig_aa_login_acct_req, __ATOMIC_ACQUIRE);
	return hakios_align_aa_url_request_obj(fn != NULL ? fn(self, _cmd) : nil, true);
}

static void (*orig_aa_ctx_appleid_hdrs)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *));
static void
hook_aa_ctx_appleid_hdrs(id self, SEL _cmd, id session, id task, id response,
                         void (^completionHandler)(BOOL, NSDictionary *))
{
	void (*fn)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *)) =
	    __atomic_load_n(&orig_aa_ctx_appleid_hdrs, __ATOMIC_ACQUIRE);
	if (fn == NULL) {
		if (completionHandler != nil) completionHandler(NO, nil);
		return;
	}
	NSURL *taskUrl = nil;
	if (completionHandler != nil && task != nil && !g_disabled && g_icloud_on) {
		id req = nil;
		if ([task respondsToSelector:@selector(currentRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(currentRequest));
		}
		if (req == nil && [task respondsToSelector:@selector(originalRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest));
		}
		if ([req isKindOfClass:[NSURLRequest class]]) {
			taskUrl = ((NSURLRequest *)req).URL;
		}
	}
	if (!hakios_is_icloud_https_url(taskUrl)) {
		fn(self, _cmd, session, task, response, completionHandler);
		return;
	}
	void (^cb)(BOOL, NSDictionary *) = [completionHandler copy];
	NSString *pathCopy = [taskUrl.path copy];
	fn(self, _cmd, session, task, response, ^(BOOL shouldRetry, NSDictionary *hdrsIn) {
		if (shouldRetry) {
			NSDictionary *ani = hakios_fetch_anisette_headers();
			NSString *gsaCi = hakios_gsa_client_info(ani);
			NSString *gsaDevId = hakios_gsa_device_id(ani);
			NSString *gsaLu = ani[@"X-Apple-I-MD-LU"];
			if (gsaCi != nil && gsaDevId != nil) {
				NSMutableDictionary *m = [hdrsIn isKindOfClass:[NSDictionary class]]
				    ? [hdrsIn mutableCopy]
				    : [NSMutableDictionary dictionaryWithCapacity:8];
				bool hasNas = (m[@"X-MMe-Nas-Qualify"] != nil);
				bool hasNasE = (m[@"X-MMe-Nas-E"] != nil);
				hakios_dict_set_ci(m, @"X-MMe-Client-Info", gsaCi);
				hakios_dict_set_ci(m, @"X-Mme-Device-Id", gsaDevId);
				hakios_dict_set_ci(m, @"Device-UDID", gsaDevId);
				hakios_dict_set_ci(m, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
				hakios_dict_set_ci(m, @"X-Apple-Device-Id", gsaDevId);
				if ([gsaLu isKindOfClass:[NSString class]] && gsaLu.length > 0) {
					hakios_dict_set_ci(m, @"X-Apple-I-MD-LU", gsaLu);
				}
				if (pathCopy != nil &&
				    ([pathCopy containsString:@"signin/v2/login"] || [pathCopy containsString:@"loginDelegates"])) {
					hakios_say("AAURLSessionCtx %s nas=%d nas_e=%d",
					    pathCopy.UTF8String ?: "?", hasNas ? 1 : 0, hasNasE ? 1 : 0);
				}
				cb(shouldRetry, [m copy]);
				return;
			}
		}
		cb(shouldRetry, hdrsIn);
	});
}

/* iOS 27 AuthKit / RemoteUI compatibility. NAC relay remains explicit; the local signer is added
 * by the nac-sapd module. No signature bytes or account data are logged. */
static NSData *
hakios_nac_sign_authkit(NSData *body)
{
	if (body == nil || body.length > HAKIOS_NAC_MAX_BODY_BYTES || hakios_is_main_thread() ||
	    hakios_nac_cb_is_open()) return nil;
	hakios_nac_signer_conf_t conf;
	hakios_read_cached_nac_conf(&conf);
	NSData *sig = nil;
	if (conf.bridge_enabled) {
		/* An explicit Mac relay owns the decision: never silently fall through to another identity source. */
		if (body.length > 0u) sig = hakios_nac_bridge_sign(&conf, body);
	} else if (hakios_nac_local_allowed(conf.bridge_enabled)) {
		long status = 0L;
		/* Prefer the self-contained ARM64 AppleAccount engine, then preserve the
		 * existing x86 AOSKit/Go relay fallback on 127.0.0.1:8099. */
		sig = hakios_nac_local_http("POST", "/absinthe-sign", body, 20000, &status, 19836);
		if (status != 200L || sig.length == 0u || sig.length > 16384u) {
			status = 0L;
			sig = hakios_nac_local_http("POST", "/absinthe-sign", body, 20000, &status, 8099);
		}
		if (status != 200L || sig.length == 0u || sig.length > 16384u) sig = nil;
	} else {
		return nil;
	}
	if (sig != nil) hakios_nac_cb_ok();
	else hakios_nac_cb_fail();
	return sig;
}

static NSString *(*orig_ak_absinthe_req)(id, SEL, NSURLRequest *);
static void (*orig_ak_absinthe_req_comp)(id, SEL, NSURLRequest *, void (^)(NSString *, NSError *));

static NSString *
hook_ak_absinthe_req(id self, SEL _cmd, NSURLRequest *req)
{
	(void)self;
	(void)_cmd;
	(void)orig_ak_absinthe_req;
	NSData *body = req.HTTPBody.length > 0u ? [req.HTTPBody copy] : [NSData data];
	NSData *sig = hakios_nac_sign_authkit(body);
	return sig.length > 0u ? [sig base64EncodedStringWithOptions:0] : nil;
}

static void
hook_ak_absinthe_req_comp(id self, SEL _cmd, NSURLRequest *req, void (^completion)(NSString *, NSError *))
{
	(void)self;
	(void)_cmd;
	(void)orig_ak_absinthe_req_comp;
	if (completion == nil) return;
	NSData *body = req.HTTPBody.length > 0u ? [req.HTTPBody copy] : [NSData data];
	void (^cb)(NSString *, NSError *) = [completion copy];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSData *sig = hakios_nac_sign_authkit(body);
			cb(sig.length > 0u ? [sig base64EncodedStringWithOptions:0] : nil, nil);
		}
	});
}

static void
hakios_align_webview_request(NSMutableURLRequest *req)
{
	if (![req isKindOfClass:[NSMutableURLRequest class]] ||
	    !hakios_is_icloud_https_url(req.URL)) {
		return;
	}
	hakios_apply_gsa_identity_to_request(req, true);
}

static void (*orig_ak_srl_sign_comp)(id, SEL, NSMutableURLRequest *, void (^)(BOOL, NSError *));
static void (*orig_ak_srl_sign_common)(id, SEL, NSMutableURLRequest *);

static void
hook_ak_srl_sign_comp(id self, SEL _cmd, NSMutableURLRequest *req, void (^completion)(BOOL, NSError *))
{
	void (*fn)(id, SEL, NSMutableURLRequest *, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_ak_srl_sign_comp, __ATOMIC_ACQUIRE);
	if (fn != NULL) {
		void (^cb)(BOOL, NSError *) = completion != nil ? [completion copy] : nil;
		fn(self, _cmd, req, ^(BOOL ok, NSError *err) {
			hakios_align_webview_request(req);
			if (cb != nil) cb(ok, err);
		});
		return;
	}
	hakios_align_webview_request(req);
	if (completion != nil) completion(YES, nil);
}

static void
hook_ak_srl_sign_common(id self, SEL _cmd, NSMutableURLRequest *req)
{
	void (*fn)(id, SEL, NSMutableURLRequest *) = __atomic_load_n(&orig_ak_srl_sign_common, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, req);
	hakios_align_webview_request(req);
}

static void (*orig_ak_add_common_hdrs)(id, SEL);

static void
hook_ak_add_common_hdrs(id self, SEL _cmd)
{
	void (*fn)(id, SEL) = __atomic_load_n(&orig_ak_add_common_hdrs, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		hakios_align_webview_request((NSMutableURLRequest *)self);
	}
}

static void (*orig_rui_load)(id, SEL, NSMutableURLRequest *);
static void (*orig_rui_load_main)(id, SEL, NSMutableURLRequest *);
static void (*orig_rui_load_main_public)(id, SEL, NSMutableURLRequest *);

static void
hook_rui_load(id self, SEL _cmd, NSMutableURLRequest *req)
{
	hakios_align_webview_request(req);
	void (*fn)(id, SEL, NSMutableURLRequest *) = __atomic_load_n(&orig_rui_load, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, req);
}

static void
hook_rui_load_main(id self, SEL _cmd, NSMutableURLRequest *req)
{
	hakios_align_webview_request(req);
	void (*fn)(id, SEL, NSMutableURLRequest *) = __atomic_load_n(&orig_rui_load_main, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, req);
}

static void
hook_rui_load_main_public(id self, SEL _cmd, NSMutableURLRequest *req)
{
	hakios_align_webview_request(req);
	void (*fn)(id, SEL, NSMutableURLRequest *) =
	    __atomic_load_n(&orig_rui_load_main_public, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, req);
}

static void (*orig_ak_session_headers)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *));

static void
hook_ak_session_headers(id self, SEL _cmd, id session, id task, id response,
    void (^completion)(BOOL, NSDictionary *))
{
	void (*fn)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *)) =
	    __atomic_load_n(&orig_ak_session_headers, __ATOMIC_ACQUIRE);
	if (fn == NULL) {
		if (completion != nil) completion(NO, nil);
		return;
	}
	NSURL *url = nil;
	if ([task respondsToSelector:@selector(currentRequest)]) {
		url = ((NSURLRequest *)((id (*)(id, SEL))objc_msgSend)(task, @selector(currentRequest))).URL;
	}
	if (url == nil && [task respondsToSelector:@selector(originalRequest)]) {
		url = ((NSURLRequest *)((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest))).URL;
	}
	if (completion == nil || (!hakios_is_icloud_https_url(url) && !hakios_is_gsa_url(url))) {
		fn(self, _cmd, session, task, response, completion);
		return;
	}
	void (^cb)(BOOL, NSDictionary *) = [completion copy];
	fn(self, _cmd, session, task, response, ^(BOOL retry, NSDictionary *headers) {
		if (retry) {
			NSDictionary *ani = hakios_fetch_anisette_headers();
			NSString *ci = hakios_gsa_client_info(ani);
			NSString *dev = hakios_gsa_device_id(ani);
			if (ci.length > 0 && dev.length > 0) {
				NSMutableDictionary *m = [headers isKindOfClass:[NSDictionary class]]
				    ? [headers mutableCopy] : [NSMutableDictionary dictionaryWithCapacity:8];
				hakios_dict_set_ci(m, @"X-MMe-Client-Info", ci);
				hakios_dict_set_ci(m, @"X-Mme-Device-Id", dev);
				hakios_dict_set_ci(m, @"Device-UDID", dev);
				hakios_dict_set_ci(m, @"X-Apple-I-Provisioning-Device-Id", dev);
				hakios_dict_set_ci(m, @"X-Apple-Device-Id", dev);
				cb(retry, [m copy]);
				return;
			}
		}
		cb(retry, headers);
	});
}

static void
install_auth_hooks(void)
{
	(void)hakios_swizzle_method("AKNativeAnisetteService",
	    "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:", false,
	    (IMP)hook_nat_fetch_anisette, (IMP *)&orig_nat_fetch_anisette);
	(void)hakios_swizzle_method("AKNativeAnisetteService", "provisionAnisetteWithCompletion:",
	    false, (IMP)hook_nat_prov, (IMP *)&orig_nat_prov);
	(void)hakios_swizzle_method("AKNativeAnisetteService", "syncAnisetteWithSIMData:completion:",
	    false, (IMP)hook_nat_sync, (IMP *)&orig_nat_sync);
	(void)hakios_swizzle_method("AKNativeAnisetteService", "eraseAnisetteWithCompletion:",
	    false, (IMP)hook_nat_erase, (IMP *)&orig_nat_erase);
	(void)hakios_swizzle_method("AKNativeAnisetteService", "legacyAnisetteDataForDSID:withCompletion:",
	    false, (IMP)hook_nat_legacy, (IMP *)&orig_nat_legacy);
	(void)hakios_swizzle_method("AKNativeAnisetteService", "fetchAttestationDataForRequestData:completion:",
	    false, (IMP)hook_nat_att_req, (IMP *)&orig_nat_att_req);
	(void)hakios_swizzle_method("AKNativeAnisetteService", "_isProcessExemptedFromVMBAA",
	    false, (IMP)hook_nat_vm_baa_exempt, (IMP *)&orig_nat_vm_baa_exempt);

	(void)hakios_swizzle_method("AKDevice", "isStrongDeviceIdentitySupported",
	    false, (IMP)hook_ak_device_strong_id, (IMP *)&orig_ak_device_strong_id);
	(void)hakios_swizzle_method("AKStrongDeviceIdentitySigner",
	    "_shouldExcludeBAAForProcessName:requestHostName:completion:", false,
	    (IMP)hook_ak_should_exclude_baa, (IMP *)&orig_ak_should_exclude_baa);
	{
		static bool s_logged_baa = false;
		bool b1 = hakios_swizzle_method("AKBAAAttestationData", "updateFromAnisetteData:",
		    false, (IMP)hook_baa_update_from_anisette, (IMP *)&orig_baa_update_from_anisette);
		bool b2 = hakios_swizzle_method("AKBAAAttestationData", "encodeWithCoder:",
		    false, (IMP)hook_baa_encode_with_coder, (IMP *)&orig_baa_encode_with_coder);
		bool b3 = hakios_swizzle_method("AKBAAAttestationData", "allHeaders",
		    false, (IMP)hook_baa_all_headers, (IMP *)&orig_baa_all_headers);
		if (g_is_akd && !s_logged_baa && (b1 || b2 || b3)) {
			s_logged_baa = true;
			hakios_say("AKBAAAttestationData hooks armed (%d/%d/%d)", b1 ? 1 : 0, b2 ? 1 : 0, b3 ? 1 : 0);
		}
	}

	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "fetchAnisetteDataForContext:provisionIfNecessary:withCompletion:", false,
	    (IMP)hook_svc_fetch, (IMP *)&orig_svc_fetch);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "fetchAnisetteDataAndProvisionIfNecessary:device:completion:", false,
	    (IMP)hook_svc_fetch_dev, (IMP *)&orig_svc_fetch_dev);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "provisionAnisetteForContext:withCompletion:", false,
	    (IMP)hook_svc_prov_ctx, (IMP *)&orig_svc_prov_ctx);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "provisionAnisetteForDevice:completion:", false,
	    (IMP)hook_svc_prov_dev, (IMP *)&orig_svc_prov_dev);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "syncAnisetteForContext:withSIMData:completion:", false,
	    (IMP)hook_svc_sync_ctx, (IMP *)&orig_svc_sync_ctx);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "syncAnisetteWithSIMData:device:completion:", false,
	    (IMP)hook_svc_sync_dev, (IMP *)&orig_svc_sync_dev);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "eraseAnisetteForDevice:completion:", false,
	    (IMP)hook_svc_erase_dev, (IMP *)&orig_svc_erase_dev);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "resetDeviceIdentityWithCompletion:", false,
	    (IMP)hook_svc_reset_id, (IMP *)&orig_svc_reset_id);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "setTimeAdjustmentWithServerTime:completion:", false,
	    (IMP)hook_svc_set_time_adj, (IMP *)&orig_svc_set_time_adj);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "refreshBAADeviceTokenWithCompletion:", false,
	    (IMP)hook_svc_refresh_baa, (IMP *)&orig_svc_refresh_baa);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "legacyAnisetteDataForDSID:device:completion:", false,
	    (IMP)hook_svc_legacy_dev, (IMP *)&orig_svc_legacy_dev);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "legacyAnisetteDataForContext:DSID:withCompletion:", false,
	    (IMP)hook_svc_legacy_ctx, (IMP *)&orig_svc_legacy_ctx);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "attestationDataForRequestData:completion:", false,
	    (IMP)hook_svc_att_req, (IMP *)&orig_svc_att_req);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "_attestationDataForRequestData:completion:", false,
	    (IMP)hook_svc_iatt_req, (IMP *)&orig_svc_iatt_req);
	(void)hakios_swizzle_method("AKAnisetteProvisioningService",
	    "attestationDataForDevice:withRequest:completion:", false,
	    (IMP)hook_svc_att_dev, (IMP *)&orig_svc_att_dev);

	(void)hakios_swizzle_method("AKAnisetteProvisioningController", "anisetteDataWithError:",
	    false, (IMP)hook_apc_data_err, (IMP *)&orig_apc_data_err);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController", "anisetteDataWithCompletion:",
	    false, (IMP)hook_apc_data_comp, (IMP *)&orig_apc_data_comp);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:error:",
	    false, (IMP)hook_apc_req_err, (IMP *)&orig_apc_req_err);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:completion:",
	    false, (IMP)hook_apc_req_comp, (IMP *)&orig_apc_req_comp);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "fetchAnisetteDataAndProvisionIfNecessary:error:", false,
	    (IMP)hook_apc_fetch_err, (IMP *)&orig_apc_fetch_err);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:", false,
	    (IMP)hook_apc_fetch_comp, (IMP *)&orig_apc_fetch_comp);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "_fetchAnisetteDataAndProvisionIfNecessary:error:", false,
	    (IMP)hook_apc_ifetch_err, (IMP *)&orig_apc_ifetch_err);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "_fetchAnisetteDataAndProvisionIfNecessary:withCompletion:", false,
	    (IMP)hook_apc_ifetch_comp, (IMP *)&orig_apc_ifetch_comp);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "legacyAnisetteDataForDSID:withCompletion:", false,
	    (IMP)hook_apc_legacy_comp, (IMP *)&orig_apc_legacy_comp);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "syncWithSIMData:completion:", false,
	    (IMP)hook_apc_sync_comp, (IMP *)&orig_apc_sync_comp);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "eraseWithCompletion:", false,
	    (IMP)hook_apc_erase_comp, (IMP *)&orig_apc_erase_comp);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "resetDeviceIdentityWithCompletion:", false,
	    (IMP)hook_apc_reset_id, (IMP *)&orig_apc_reset_id);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "setTimeAdjustmentWithServerTime:completion:", false,
	    (IMP)hook_apc_set_time_adj, (IMP *)&orig_apc_set_time_adj);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "refreshBAADeviceTokenWithCompletion:", false,
	    (IMP)hook_apc_refresh_baa, (IMP *)&orig_apc_refresh_baa);
	(void)hakios_swizzle_method("AKAnisetteProvisioningController",
	    "provisionWithCompletion:", false,
	    (IMP)hook_apc_prov_comp, (IMP *)&orig_apc_prov_comp);

	if (g_is_akd) {
		static bool s_logged_aias = false;
		(void)hakios_swizzle_method("AKAppleIDPushHelperService", "_publicAPSToken",
		    false, (IMP)hook_ak_public_aps_token, (IMP *)&orig_ak_public_aps_token);
		(void)hakios_swizzle_method("AKAppleIDPushHelperService", "_shouldProcessPushMessage:withAccount:",
		    false, (IMP)hook_ak_should_process_push, (IMP *)&orig_ak_should_process_push);
		if (hakios_swizzle_method("AIASSession",
		    "requestWithURL:data:clientInfo:proxiedClientInfo:companionClientInfo:"
		    "appleITeamId:appleIClientId:additionalHeaders:", false,
		    (IMP)hook_aias_request_with_url, (IMP *)&orig_aias_req_with_url) && !s_logged_aias) {
			s_logged_aias = true;
			hakios_say("AIASSession hook armed");
		}
	}
	(void)hakios_swizzle_method("AKAppleIDPushHelperService", "publicAPSTokenString",
	    false, (IMP)hook_ak_public_aps_token_string, (IMP *)&orig_ak_public_aps_token_string);

	(void)hakios_swizzle_method("AKAppleIDServerResourceLoadDelegate", "signRequest:",
	    false, (IMP)hook_ak_sign_request, (IMP *)&orig_ak_sign_request);
	(void)hakios_swizzle_method("AKAppleIDServerResourceLoadDelegate", "signRequest:withCompletionHandler:",
	    false, (IMP)hook_ak_srl_sign_comp, (IMP *)&orig_ak_srl_sign_comp);
	(void)hakios_swizzle_method("AKAppleIDServerResourceLoadDelegate", "signRequestWithCommonHeaders:",
	    false, (IMP)hook_ak_srl_sign_common, (IMP *)&orig_ak_srl_sign_common);
	(void)hakios_swizzle_method("AKAbsintheSigner", "signatureForURLRequest:",
	    false, (IMP)hook_ak_absinthe_req, (IMP *)&orig_ak_absinthe_req);
	(void)hakios_swizzle_method("AKAbsintheSigner", "signatureForURLRequest:completionHandler:",
	    false, (IMP)hook_ak_absinthe_req_comp, (IMP *)&orig_ak_absinthe_req_comp);
	(void)hakios_swizzle_method("RUIHTTPRequest", "loadRequest:",
	    false, (IMP)hook_rui_load, (IMP *)&orig_rui_load);
	(void)hakios_swizzle_method("RUIHTTPRequest", "_loadRequestMain:",
	    false, (IMP)hook_rui_load_main, (IMP *)&orig_rui_load_main);
	(void)hakios_swizzle_method("RUIHTTPRequest", "loadRequestOnMainThread:",
	    false, (IMP)hook_rui_load_main_public, (IMP *)&orig_rui_load_main_public);
	(void)hakios_swizzle_method("AKAppleIDSession",
	    "URLSession:task:getAppleIDHeadersForResponse:completionHandler:", false,
	    (IMP)hook_ak_session_headers, (IMP *)&orig_ak_session_headers);
	(void)hakios_swizzle_method("NSMutableURLRequest", "ak_addAnisetteHeaders",
	    false, (IMP)hook_ak_add_ani_hdrs, (IMP *)&orig_ak_add_ani_hdrs);
	(void)hakios_swizzle_method("NSMutableURLRequest", "ak_addCommonHeaders",
	    false, (IMP)hook_ak_add_common_hdrs, (IMP *)&orig_ak_add_common_hdrs);
	(void)hakios_swizzle_method("NSMutableURLRequest", "ak_addAttestationDataHeaders",
	    false, (IMP)hook_ak_add_att_hdrs, (IMP *)&orig_ak_add_att_hdrs);
	(void)hakios_swizzle_method("NSMutableURLRequest", "ak_addClientInfoHeader",
	    false, (IMP)hook_ak_add_client_info_hdr, (IMP *)&orig_ak_add_client_info_hdr);
	(void)hakios_swizzle_method("NSMutableURLRequest", "ak_addDeviceUDIDHeader",
	    false, (IMP)hook_ak_add_dev_udid_hdr, (IMP *)&orig_ak_add_dev_udid_hdr);
	(void)hakios_swizzle_method("NSMutableURLRequest", "ak_addProvisioningUDIDHeader",
	    false, (IMP)hook_ak_add_prov_udid_hdr, (IMP *)&orig_ak_add_prov_udid_hdr);
	(void)hakios_swizzle_method("NSMutableURLRequest", "aa_addDeviceIDHeader",
	    false, (IMP)hook_aa_add_devid_hdr, (IMP *)&orig_aa_add_devid_hdr);
	(void)hakios_swizzle_method("AADeviceProvisioningSession", "deviceProvisioningInfo",
	    false, (IMP)hook_aa_dev_prov_info, (IMP *)&orig_aa_dev_prov_info);
	(void)hakios_swizzle_method("AAURLSessionContext",
	    "_additionalAbsintheHeadersForData:withFlowID:completion:", false,
	    (IMP)hook_aa_absinthe_flow, (IMP *)&orig_aa_absinthe_flow);
	(void)hakios_swizzle_method("AAURLSessionContext",
	    "_additionalAbsintheHeadersForData:completion:", false,
	    (IMP)hook_aa_absinthe_noflow, (IMP *)&orig_aa_absinthe_noflow);
	(void)hakios_swizzle_method("AARequest", "urlRequest",
	    false, (IMP)hook_aa_base_req, (IMP *)&orig_aa_base_req);
	(void)hakios_swizzle_method("AALoginDelegatesRequest", "urlRequest",
	    false, (IMP)hook_aa_login_delegates_req, (IMP *)&orig_aa_login_delegates_req);
	(void)hakios_swizzle_method("AALoginAccountRequest", "urlRequest",
	    false, (IMP)hook_aa_login_acct_req, (IMP *)&orig_aa_login_acct_req);
	(void)hakios_swizzle_method("AAURLSessionContext",
	    "URLSession:task:getAppleIDHeadersForResponse:completionHandler:", false,
	    (IMP)hook_aa_ctx_appleid_hdrs, (IMP *)&orig_aa_ctx_appleid_hdrs);

	if (hakios_proc_wants_nac_hooks(g_proc)) {
		(void)hakios_swizzle_method("AAAbsintheSigner", "signatureForData:completion:",
		    false, (IMP)hook_aa_absinthe_signer_sig, (IMP *)&orig_aa_absinthe_signer_sig);
		(void)hakios_swizzle_method("AALoginAccountResponse", "_parseResponse:responseBody:",
		    false, (IMP)hook_aa_login_acct_parse, (IMP *)&orig_aa_login_acct_parse);
	}
}

/* Explicit local-NAC-only mode: no account, keychain, store, or WebView behavior is enabled as a side effect. */
static void
install_nac_only_hooks(void)
{
	if (!hakios_proc_wants_nac_hooks(g_proc)) return;
	(void)hakios_swizzle_method("AAAbsintheSigner", "signatureForData:completion:",
	    false, (IMP)hook_aa_absinthe_signer_sig, (IMP *)&orig_aa_absinthe_signer_sig);
	(void)hakios_swizzle_method("AKAbsintheSigner", "signatureForURLRequest:",
	    false, (IMP)hook_ak_absinthe_req, (IMP *)&orig_ak_absinthe_req);
	(void)hakios_swizzle_method("AKAbsintheSigner", "signatureForURLRequest:completionHandler:",
	    false, (IMP)hook_ak_absinthe_req_comp, (IMP *)&orig_ak_absinthe_req_comp);
	(void)hakios_swizzle_method("AAURLSessionContext",
	    "_additionalAbsintheHeadersForData:withFlowID:completion:", false,
	    (IMP)hook_aa_absinthe_flow, (IMP *)&orig_aa_absinthe_flow);
	(void)hakios_swizzle_method("AAURLSessionContext",
	    "_additionalAbsintheHeadersForData:completion:", false,
	    (IMP)hook_aa_absinthe_noflow, (IMP *)&orig_aa_absinthe_noflow);
}

/* cloudd dual-persona normalization (AppleAuthStoreCompat, 5f35c8e). Only the legacy
 * synthetic group persona is changed; the real Personal persona is resolved once and cached. */
#define HAKIOS_LEGACY_PERSONA "11111111-1111-4111-8111-000000000501"
#define HAKIOS_PERSONAL_PERSONA_FALLBACK "FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5"

static pthread_mutex_t g_persona_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_persona_id[64] = "";
static NSUInteger g_persona_type = 0u;
static bool g_persona_resolved = false;
static _Thread_local int t_in_persona_resolve = 0;

static bool
hakios_is_legacy_persona(const char *s)
{
	return s != NULL && strlen(s) == sizeof(HAKIOS_LEGACY_PERSONA) - 1u &&
	       strcasecmp(s, HAKIOS_LEGACY_PERSONA) == 0;
}

static NSString *
hakios_real_personal_persona(NSUInteger *type_out)
{
	pthread_mutex_lock(&g_persona_mu);
	bool ready = g_persona_resolved;
	char cached[64];
	strlcpy(cached, g_persona_id, sizeof(cached));
	NSUInteger cached_type = g_persona_type;
	pthread_mutex_unlock(&g_persona_mu);
	if (ready && cached[0] != '\0') {
		if (type_out != NULL) *type_out = cached_type;
		return [NSString stringWithUTF8String:cached];
	}
	if (t_in_persona_resolve > 0) {
		if (type_out != NULL) *type_out = 1u;
		return @HAKIOS_PERSONAL_PERSONA_FALLBACK;
	}

	t_in_persona_resolve++;
	NSString *found = nil;
	NSUInteger found_type = 0u;
	Class ckp = objc_getClass("CKPersona");
	if (ckp != Nil) {
		SEL sels[2] = { sel_registerName("launchPersona"), sel_registerName("currentPersona") };
		for (size_t i = 0; i < 2 && found == nil; i++) {
			if (![ckp respondsToSelector:sels[i]]) continue;
			id p = ((id (*)(id, SEL))objc_msgSend)(ckp, sels[i]);
			SEL idSel = sel_registerName("identifier");
			if (p == nil || ![p respondsToSelector:idSel]) continue;
			SEL dsSel = sel_registerName("isDataSeparated");
			if ([p respondsToSelector:dsSel] &&
			    ((NSInteger (*)(id, SEL))objc_msgSend)(p, dsSel) == 1) continue;
			id pid = ((id (*)(id, SEL))objc_msgSend)(p, idSel);
			if ([pid isKindOfClass:[NSString class]] && !hakios_is_legacy_persona([pid UTF8String]) &&
			    [pid length] > 0) {
				found = (NSString *)pid;
				SEL typeSel = sel_registerName("type");
				if ([p respondsToSelector:typeSel]) {
					found_type = ((NSUInteger (*)(id, SEL))objc_msgSend)(p, typeSel);
				}
			}
		}
	}
	if (found == nil) {
		Class um = objc_getClass("UMUserPersonaAttributes");
		SEL attrSel = sel_registerName("personaAttributesForPersonaType:");
		if (um != Nil && [um respondsToSelector:attrSel]) {
			id attrs = ((id (*)(id, SEL, NSUInteger))objc_msgSend)(um, attrSel, 0u);
			SEL uniqSel = sel_registerName("userPersonaUniqueString");
			id pid = [attrs respondsToSelector:uniqSel]
			    ? ((id (*)(id, SEL))objc_msgSend)(attrs, uniqSel) : nil;
			if ([pid isKindOfClass:[NSString class]] && [pid length] > 0 &&
			    !hakios_is_legacy_persona([pid UTF8String])) {
				found = (NSString *)pid;
			}
		}
	}
	t_in_persona_resolve--;

	const char *final_id = (found != nil && found.UTF8String != NULL && found.UTF8String[0] != '\0')
	    ? found.UTF8String : HAKIOS_PERSONAL_PERSONA_FALLBACK;
	if (found_type == 0u) found_type = 1u;
	pthread_mutex_lock(&g_persona_mu);
	if (!g_persona_resolved) {
		strlcpy(g_persona_id, final_id, sizeof(g_persona_id));
		g_persona_type = found_type;
		g_persona_resolved = true;
	}
	strlcpy(cached, g_persona_id, sizeof(cached));
	cached_type = g_persona_type;
	pthread_mutex_unlock(&g_persona_mu);
	if (type_out != NULL) *type_out = cached_type;
	return [NSString stringWithUTF8String:cached];
}

static NSString *
hakios_normalize_persona(id value, NSUInteger *type_out)
{
	if (!g_cloudd_persona_on || ![value isKindOfClass:[NSString class]] ||
	    !hakios_is_legacy_persona([(NSString *)value UTF8String])) {
		return value;
	}
	return hakios_real_personal_persona(type_out);
}

static id (*orig_ckp_with_id)(id, SEL, NSString *, NSError *__autoreleasing *);
static id
hook_ckp_with_id(id self, SEL _cmd, NSString *identifier, NSError *__autoreleasing *error)
{
	id (*fn)(id, SEL, NSString *, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ckp_with_id, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, hakios_normalize_persona(identifier, NULL), error) : nil;
}

typedef id (*hakios_ckp_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSString *, NSUInteger)
    __attribute__((ns_returns_retained));
static hakios_ckp_init_fn_t orig_ckp_init;
__attribute__((ns_returns_retained)) static id
hook_ckp_init(__attribute__((ns_consumed)) id self, SEL _cmd, NSString *identifier, NSUInteger type)
{
	NSUInteger resolved = 0u;
	NSString *eff = hakios_normalize_persona(identifier, &resolved);
	if (eff != identifier && type == 0u && resolved != 0u) type = resolved;
	hakios_ckp_init_fn_t fn = __atomic_load_n(&orig_ckp_init, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, eff, type) : nil;
}

static id (*orig_um_attrs)(id, SEL, NSString *);
static id
hook_um_attrs(id self, SEL _cmd, NSString *identifier)
{
	id (*fn)(id, SEL, NSString *) = __atomic_load_n(&orig_um_attrs, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, hakios_normalize_persona(identifier, NULL)) : nil;
}

static id (*orig_um_attrs_err)(id, SEL, NSString *, NSError *__autoreleasing *);
static id
hook_um_attrs_err(id self, SEL _cmd, NSString *identifier, NSError *__autoreleasing *error)
{
	id (*fn)(id, SEL, NSString *, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_um_attrs_err, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, hakios_normalize_persona(identifier, NULL), error) : nil;
}

static id (*orig_ckd_primary)(id, SEL, NSString *);
static id
hook_ckd_primary(id self, SEL _cmd, NSString *identifier)
{
	id (*fn)(id, SEL, NSString *) = __atomic_load_n(&orig_ckd_primary, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, hakios_normalize_persona(identifier, NULL)) : nil;
}

static void
install_cloudd_persona_hooks(void)
{
	if (!g_is_cloudd || !g_cloudd_persona_on) return;
	(void)hakios_swizzle_method("CKPersona", "personaWithIdentifier:error:", true,
	    (IMP)hook_ckp_with_id, (IMP *)&orig_ckp_with_id);
	(void)hakios_swizzle_method("CKPersona", "initWithIdentifier:type:", false,
	    (IMP)hook_ckp_init, (IMP *)&orig_ckp_init);
	(void)hakios_swizzle_method("UMUserPersonaAttributes", "personaAttributesForPersonaUniqueString:",
	    true, (IMP)hook_um_attrs, (IMP *)&orig_um_attrs);
	(void)hakios_swizzle_method("UMUserPersonaAttributes", "personaAttributesForPersonaUniqueString:withError:",
	    true, (IMP)hook_um_attrs_err, (IMP *)&orig_um_attrs_err);
	(void)hakios_swizzle_method("CKDAccountStore", "primaryAccountWithPersonaIdentifier:", false,
	    (IMP)hook_ckd_primary, (IMP *)&orig_ckd_primary);
}

/* ============================================================================
 * Module 4: cloudd *.icloud.com Header Alignment & icloud-content.com H3 Guard
 * ============================================================================ */

static id (*orig_c2_copy_decorate_req)(id, SEL, id) NS_RETURNS_RETAINED;
static NS_RETURNS_RETAINED id
hook_c2_copy_decorate_req(id self, SEL _cmd, id req)
{
	id (*fn)(id, SEL, id) NS_RETURNS_RETAINED = __atomic_load_n(&orig_c2_copy_decorate_req, __ATOMIC_ACQUIRE);
	id decorated = fn != NULL ? fn(self, _cmd, req) : nil;
	if (g_is_cloudd && g_icloud_on && !g_disabled && decorated != nil &&
	    [decorated isKindOfClass:[NSURLRequest class]]) {
		NSURL *url = ((NSURLRequest *)decorated).URL;
		if (hakios_is_icloud_https_url(url) && [decorated isKindOfClass:[NSMutableURLRequest class]]) {
			NSDictionary *ani = hakios_fetch_anisette_headers();
			NSString *gsaCi = hakios_gsa_client_info(ani);
			NSString *gsaDevId = hakios_gsa_device_id(ani);
			if (gsaCi != nil && gsaDevId != nil) {
				NSMutableURLRequest *mreq = (NSMutableURLRequest *)decorated;
				[mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
				if ([mreq valueForHTTPHeaderField:@"X-CloudKit-DeviceID"] != nil) {
					[mreq setValue:gsaDevId forHTTPHeaderField:@"X-CloudKit-DeviceID"];
				}
				if ([mreq valueForHTTPHeaderField:@"X-Mme-Device-Id"] != nil) {
					[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
				}
				if ([mreq valueForHTTPHeaderField:@"X-Apple-Device-Id"] != nil) {
					[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
				}
			}
		}
		if (hakios_is_icloud_content_url(url)) {
			SEL setH3 = sel_registerName("setAssumesHTTP3Capable:");
			if ([decorated respondsToSelector:setH3]) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(decorated, setH3, NO);
			}
		}
	}
	return decorated;
}

static void (*orig_c2_set_http3)(id, SEL, BOOL);
static void
hook_c2_set_http3(id self, SEL _cmd, BOOL enabled)
{
	void (*fn)(id, SEL, BOOL) = __atomic_load_n(&orig_c2_set_http3, __ATOMIC_ACQUIRE);
	if (fn != NULL) {
		fn(self, _cmd, (g_is_cloudd && g_icloud_on && !g_disabled) ? NO : enabled);
	}
}

static void
install_cloudd_hooks(void)
{
	(void)hakios_swizzle_method("C2RequestOptions", "copyAndDecorateRequest:",
	    false, (IMP)hook_c2_copy_decorate_req, (IMP *)&orig_c2_copy_decorate_req);
	(void)hakios_swizzle_method("C2RequestOptions", "set_allowsHTTP3:",
	    false, (IMP)hook_c2_set_http3, (IMP *)&orig_c2_set_http3);
}

/* ============================================================================
 * Module 5: apsd Standalone PKCS#12 Client Identity & BAA Opt-Out (strictly apsd)
 * ============================================================================ */

static pthread_mutex_t g_apsd_mu = PTHREAD_MUTEX_INITIALIZER;
static SecIdentityRef g_apsd_identity = NULL;
static int64_t g_apsd_last_attempt_ms = 0LL;

static BOOL (*orig_aps_baa_enabled)(id, SEL);
static BOOL (*orig_aps_use_multi)(id, SEL);
static BOOL (*orig_aps_dev_id_supported)(id, SEL);
static BOOL (*orig_aps_albert_supported)(id, SEL);
static void (*orig_aps_copy_identity)(id, SEL, SecIdentityRef *);
static BOOL (*orig_aps_underlying_changed)(id, SEL);

static void
hakios_secure_zero(void *buf, size_t len)
{
	volatile unsigned char *p = (volatile unsigned char *)buf;
	for (size_t i = 0u; i < len; i++) {
		p[i] = 0u;
	}
}

static bool
hakios_read_private_file(const char *path, size_t min_len, size_t cap, uint8_t *buf, size_t *out_len)
{
	if (out_len != NULL) *out_len = 0u;
	int fd = hakios_open_retry(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return false;

	struct stat st;
	if (fstat(fd, &st) != 0 ||
	    !hakios_private_file_validate_stat((uint32_t)st.st_mode, (int64_t)st.st_size, min_len, cap)) {
		close(fd);
		return false;
	}
	size_t target = (size_t)st.st_size;
	size_t off = 0u;
	while (off < target) {
		ssize_t r = read(fd, buf + off, target - off);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) { close(fd); return false; }
		off += (size_t)r;
	}
	close(fd);
	if (out_len != NULL) *out_len = off;
	return true;
}

static void
hakios_apsd_load_p12_locked(void)
{
	static const char *const k_p12_paths[2] = {
		HAKIOS_AUTH_APNS_P12_PRIMARY,
		HAKIOS_AUTH_APNS_P12_FALLBACK,
	};
	static const char *const k_pass_paths[2] = {
		HAKIOS_AUTH_APNS_PASS_PRIMARY,
		HAKIOS_AUTH_APNS_PASS_FALLBACK,
	};
	uint8_t *p12_buf = (uint8_t *)malloc(HAKIOS_APNS_P12_MAX_BYTES);
	if (p12_buf == NULL) return;

	size_t p12_len = 0u;
	int chosen = -1;
	for (int i = 0; i < 2; i++) {
		if (hakios_read_private_file(k_p12_paths[i], HAKIOS_APNS_P12_MIN_BYTES,
		    HAKIOS_APNS_P12_MAX_BYTES, p12_buf, &p12_len)) {
			chosen = i;
			break;
		}
	}
	if (chosen < 0) {
		hakios_secure_zero(p12_buf, HAKIOS_APNS_P12_MAX_BYTES);
		free(p12_buf);
		return;
	}

	char pass_buf[HAKIOS_APNS_PASS_MAX_BYTES + 1u];
	memset(pass_buf, 0, sizeof(pass_buf));
	size_t pass_len = 0u;
	if (hakios_read_private_file(k_pass_paths[chosen], 0u, HAKIOS_APNS_PASS_MAX_BYTES,
	    (uint8_t *)pass_buf, &pass_len)) {
		pass_buf[pass_len] = '\0';
		pass_buf[strcspn(pass_buf, "\r\n")] = '\0';
	}

	@autoreleasepool {
		NSData *p12Data = [NSData dataWithBytes:p12_buf length:p12_len];
		NSString *p12Pass = [NSString stringWithUTF8String:pass_buf] ?: @"";
		NSDictionary *opts = @{ (__bridge id)kSecImportExportPassphrase: p12Pass };
		CFArrayRef items = NULL;
		OSStatus st = SecPKCS12Import((__bridge CFDataRef)p12Data, (__bridge CFDictionaryRef)opts, &items);
		if (st == errSecSuccess && items != NULL) {
			CFIndex cnt = CFArrayGetCount(items);
			for (CFIndex i = 0; i < cnt; i++) {
				CFTypeRef elem = CFArrayGetValueAtIndex(items, i);
				if (elem == NULL || CFGetTypeID(elem) != CFDictionaryGetTypeID()) continue;
				CFTypeRef val = CFDictionaryGetValue((CFDictionaryRef)elem, kSecImportItemIdentity);
				if (val == NULL || CFGetTypeID(val) != SecIdentityGetTypeID()) continue;
				SecIdentityRef ident = (SecIdentityRef)val;
				SecCertificateRef cert = NULL;
				SecKeyRef pkey = NULL;
				OSStatus c_st = SecIdentityCopyCertificate(ident, &cert);
				OSStatus k_st = SecIdentityCopyPrivateKey(ident, &pkey);
				if (c_st == errSecSuccess && cert != NULL && k_st == errSecSuccess && pkey != NULL) {
					g_apsd_identity = (SecIdentityRef)CFRetain(ident);
					hakios_say("loaded standalone APNs P12 identity (%s, %zu B)",
					    k_p12_paths[chosen], p12_len);
				}
				if (cert != NULL) CFRelease(cert);
				if (pkey != NULL) CFRelease(pkey);
				if (g_apsd_identity != NULL) break;
			}
			CFRelease(items);
		} else {
			hakios_say("SecPKCS12Import failed (status=%d, path=%s)", (int)st, k_p12_paths[chosen]);
		}
	}

	hakios_secure_zero(pass_buf, sizeof(pass_buf));
	hakios_secure_zero(p12_buf, HAKIOS_APNS_P12_MAX_BYTES);
	free(p12_buf);
}

static SecIdentityRef
hakios_apsd_copy_identity(void)
{
	if (!g_is_apsd || !g_apns_on || g_disabled) return NULL;
	pthread_mutex_lock(&g_apsd_mu);
	if (g_apsd_identity != NULL) {
		SecIdentityRef out = (SecIdentityRef)CFRetain(g_apsd_identity);
		pthread_mutex_unlock(&g_apsd_mu);
		return out;
	}
	int64_t now = hakios_monotonic_ms();
	if (g_apsd_last_attempt_ms == 0LL || (now - g_apsd_last_attempt_ms) >= HAKIOS_AUTH_RETRY_TTL_MS) {
		g_apsd_last_attempt_ms = now;
		hakios_apsd_load_p12_locked();
	}
	SecIdentityRef out = g_apsd_identity != NULL ? (SecIdentityRef)CFRetain(g_apsd_identity) : NULL;
	pthread_mutex_unlock(&g_apsd_mu);
	return out;
}

static bool
hakios_apsd_has_identity(void)
{
	SecIdentityRef ident = hakios_apsd_copy_identity();
	if (ident != NULL) {
		CFRelease(ident);
		return true;
	}
	return false;
}

static BOOL
hook_aps_baa_enabled(id self, SEL _cmd)
{
	if (g_is_apsd && g_apns_on && !g_disabled && hakios_apsd_has_identity()) return NO;
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_baa_enabled, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_use_multi(id self, SEL _cmd)
{
	if (g_is_apsd && g_apns_on && !g_disabled && hakios_apsd_has_identity()) return NO;
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_use_multi, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_dev_id_supported(id self, SEL _cmd)
{
	if (g_is_apsd && g_apns_on && !g_disabled && hakios_apsd_has_identity()) return NO;
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_dev_id_supported, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_albert_supported(id self, SEL _cmd)
{
	if (g_is_apsd && g_apns_on && !g_disabled && hakios_apsd_has_identity()) return YES;
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_albert_supported, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static void
hook_aps_copy_identity(id self, SEL _cmd, SecIdentityRef *outIdentity)
{
	SecIdentityRef ident = hakios_apsd_copy_identity();
	if (ident != NULL) {
		if (outIdentity != NULL) *outIdentity = ident;
		else CFRelease(ident);
		return;
	}
	void (*fn)(id, SEL, SecIdentityRef *) = __atomic_load_n(&orig_aps_copy_identity, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, outIdentity);
}

static BOOL
hook_aps_underlying_changed(id self, SEL _cmd)
{
	if (hakios_apsd_has_identity()) return NO;
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_underlying_changed, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static void
install_apsd_hooks(void)
{
	(void)hakios_swizzle_method("APSIdentityUtilities", "baaPushIdentityEnabled",
	    false, (IMP)hook_aps_baa_enabled, (IMP *)&orig_aps_baa_enabled);
	(void)hakios_swizzle_method("APSIdentityUtilities", "useMultiIdentityProvider",
	    false, (IMP)hook_aps_use_multi, (IMP *)&orig_aps_use_multi);
	(void)hakios_swizzle_method("APSIdentityUtilities", "deviceIdentitySupported",
	    false, (IMP)hook_aps_dev_id_supported, (IMP *)&orig_aps_dev_id_supported);
	(void)hakios_swizzle_method("APSIdentityUtilities", "albertIdentitySupported",
	    false, (IMP)hook_aps_albert_supported, (IMP *)&orig_aps_albert_supported);
	(void)hakios_swizzle_method("APSKeychainClientIdentityProvider", "_copyClientIdentityFromKeychain:",
	    false, (IMP)hook_aps_copy_identity, (IMP *)&orig_aps_copy_identity);
	(void)hakios_swizzle_method("APSKeychainClientIdentityProvider", "hasUnderlyingIdentityChanged",
	    false, (IMP)hook_aps_underlying_changed, (IMP *)&orig_aps_underlying_changed);
}

/* ============================================================================
 * Module 6: AMS Store Anisette (V1 MD + V1.5 AMD), ProvisionTask, Keybag (/kbsync),
 *           FairPlay Guard & Remote Security Signing Opt-Out
 *   Active in Preferences (Settings -> Media & Purchases), accountsd, amsaccountsd,
 *   itunesstored, appstored, storekitd, AppStore, amsengagementd when g_icloud_on.
 * ============================================================================ */

static _Thread_local int t_in_ams_loopback = 0;

static NSData *
hakios_loopback_http(const char *method, const char *req_path, const char *content_type,
    NSData *req_body, int timeout_sec, long *status_out)
{
	if (status_out != NULL) *status_out = 0;
	if (t_in_ams_loopback > 0 || method == NULL || req_path == NULL || req_path[0] != '/') {
		return nil;
	}
	char url_str[256];
	if (!hakios_read_anisette_url(url_str, sizeof(url_str))) {
		return nil;
	}
	char host[128], base_path[128];
	uint16_t port = 0;
	if (!rw_anisette_parse_http_endpoint(url_str, host, sizeof(host), &port, base_path, sizeof(base_path)) ||
	    !rw_anisette_is_loopback_url(url_str)) {
		return nil;
	}

	t_in_ams_loopback++;
	bool is_main = hakios_is_main_thread();
	int io_ms = (int)rw_sync_http_loopback_timeout_ms(timeout_sec > 0 ? timeout_sec : 20, is_main);
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		t_in_ams_loopback--;
		return nil;
	}
	hakios_configure_loopback_socket(fd, is_main ? 80 : 1000, io_ms);

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_len = sizeof(sa);
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc;
	do { rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa)); } while (rc < 0 && errno == EINTR);
	if (rc != 0) {
		close(fd);
		t_in_ams_loopback--;
		if (is_main && __atomic_exchange_n(&g_ams_warmup_inflight, 1, __ATOMIC_ACQ_REL) == 0) {
			char *warm_method = strdup(method);
			char *warm_path = strdup(req_path);
			char *warm_type = content_type != NULL ? strdup(content_type) : NULL;
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				long warm_status = 0L;
				@autoreleasepool {
					(void)hakios_loopback_http(warm_method, warm_path, warm_type, req_body, timeout_sec, &warm_status);
				}
				free(warm_method);
				free(warm_path);
				free(warm_type);
				__atomic_store_n(&g_ams_warmup_inflight, 0, __ATOMIC_RELEASE);
			});
		}
		return nil;
	}

	const uint8_t *bptr = req_body.length > 0 ? (const uint8_t *)req_body.bytes : NULL;
	size_t blen = (size_t)req_body.length;
	char hdr[512];
	int hlen;
	if (blen > 0u && content_type != NULL) {
		hlen = snprintf(hdr, sizeof(hdr),
		    "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
		    method, req_path, (unsigned)port, content_type, blen);
	} else {
		hlen = snprintf(hdr, sizeof(hdr),
		    "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
		    method, req_path, (unsigned)port, blen);
	}
	bool send_ok = (hlen > 0 && hlen < (int)sizeof(hdr));
	size_t off = 0u;
	while (send_ok && off < (size_t)hlen) {
		ssize_t w = send(fd, hdr + off, (size_t)hlen - off, 0);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) { send_ok = false; break; }
		off += (size_t)w;
	}
	off = 0u;
	while (send_ok && off < blen) {
		ssize_t w = send(fd, bptr + off, blen - off, 0);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) { send_ok = false; break; }
		off += (size_t)w;
	}
	if (!send_ok) {
		close(fd);
		t_in_ams_loopback--;
		return nil;
	}

	NSMutableData *raw = [NSMutableData dataWithCapacity:4096];
	uint8_t chunk[2048];
	while (raw.length < 65536u) {
		ssize_t r = recv(fd, chunk, sizeof(chunk), 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		[raw appendBytes:chunk length:(NSUInteger)r];
	}
	close(fd);
	t_in_ams_loopback--;

	if (raw.length < 16u) return nil;
	const uint8_t *bytes = (const uint8_t *)raw.bytes;
	NSUInteger len = raw.length;
	NSUInteger sep = NSNotFound;
	for (NSUInteger i = 0; i + 3 < len; i++) {
		if (bytes[i] == '\r' && bytes[i + 1] == '\n' && bytes[i + 2] == '\r' && bytes[i + 3] == '\n') {
			sep = i;
			break;
		}
	}
	if (sep == NSNotFound) return nil;

	long code = 0;
	const char *sp = (const char *)memchr(bytes, ' ', sep);
	if (sp != NULL && (NSUInteger)(sp - (const char *)bytes) + 4u <= sep) {
		code = strtol(sp + 1, NULL, 10);
	}
	if (status_out != NULL) *status_out = code;
	NSUInteger body_off = sep + 4u;
	if (body_off >= len) return [NSData data];
	return [NSData dataWithBytes:(bytes + body_off) length:(len - body_off)];
}

static uint64_t
hakios_extract_dsid_obj(id obj)
{
	if ([obj isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)obj unsignedLongLongValue];
	}
	if ([obj isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)obj UTF8String], &v)) {
			return v;
		}
	}
	return 0ULL;
}

static uint64_t
hakios_account_dsid(id account)
{
	if (account == nil) return 0ULL;
	SEL dsidSel = sel_registerName("ams_DSID");
	if (![account respondsToSelector:dsidSel]) return 0ULL;
	id d = ((id (*)(id, SEL))objc_msgSend)(account, dsidSel);
	return hakios_extract_dsid_obj(d);
}

static NSDictionary *
hakios_ams_anisette_headers(long type, id account)
{
	if (type == 2L) {
		long st = 0;
		NSData *resp = hakios_loopback_http("GET", "/store", NULL, nil, 25, &st);
		if (st == 200 && resp.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				NSDictionary *d = (NSDictionary *)parsed;
				id otp = d[@"X-Apple-AMD"];
				id mid = d[@"X-Apple-AMD-M"];
				if ([otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0 &&
				    [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0) {
					static int s_amd_ok = 0;
					if (__atomic_add_fetch(&s_amd_ok, 1, __ATOMIC_RELAXED) <= 4) {
						hakios_say("AMSAnisette type=2 (/store) OK");
					}
					return @{ @"X-Apple-AMD": otp, @"X-Apple-AMD-M": mid };
				}
			}
		}
		static int s_amd_fail = 0;
		if (__atomic_add_fetch(&s_amd_fail, 1, __ATOMIC_RELAXED) <= 4) {
			hakios_say("AMSAnisette type=2 (/store) FAIL http=%ld", st);
		}
		return nil;
	}
	if (type == 1L) {
		uint64_t dsid = hakios_account_dsid(account);
		if (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL)) {
			return @{};
		}
		char path[96];
		snprintf(path, sizeof(path), "/md?dsid=%llu", (unsigned long long)dsid);
		long st = 0;
		NSData *resp = hakios_loopback_http("GET", path, NULL, nil, 20, &st);
		if (st == 200 && resp.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				NSDictionary *d = (NSDictionary *)parsed;
				id otp = d[@"X-Apple-MD"];
				id mid = d[@"X-Apple-MD-M"];
				if ([otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0 &&
				    [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0) {
					static int s_md_ok = 0;
					if (__atomic_add_fetch(&s_md_ok, 1, __ATOMIC_RELAXED) <= 4) {
						hakios_say("AMSAnisette type=1 (/md) OK");
					}
					return @{ @"X-Apple-MD": otp, @"X-Apple-MD-M": mid };
				}
			}
		}
		if (st == 404) {
			static int s_md_404 = 0;
			if (__atomic_add_fetch(&s_md_404, 1, __ATOMIC_RELAXED) <= 6) {
				hakios_say("AMSAnisette type=1 unprovisioned (404) -> empty dict (await SP)");
			}
			return @{};
		}
	}
	return nil;
}

static id (*orig_ams_ani_ihdrs)(id, SEL, id, id, long);
static id
hook_ams_ani_ihdrs(id self, SEL _cmd, id req, id account, long type)
{
	NSDictionary *hdrs = hakios_ams_anisette_headers(type, account);
	if (hdrs != nil) {
		return hdrs;
	}
	id (*fn)(id, SEL, id, id, long) = __atomic_load_n(&orig_ams_ani_ihdrs, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, req, account, type) : nil;
}

static id (*orig_ams_ani_handle_action)(id, SEL, id, id, id, long, id);
static id
hook_ams_ani_handle_action(id self, SEL _cmd, id actionName, id actionData, id account, long type, id bag)
{
	static int s_act_log = 0;
	if (__atomic_add_fetch(&s_act_log, 1, __ATOMIC_RELAXED) <= 12) {
		const char *an = [actionName isKindOfClass:[NSString class]] ? [(NSString *)actionName UTF8String] : "(nil)";
		unsigned long dlen = [actionData isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)actionData length] : 0UL;
		hakios_say("AMSAnisette action=%s type=%ld data=%luB", an ? an : "(nil)", type, dlen);
	}
	id (*fn)(id, SEL, id, id, id, long, id) = __atomic_load_n(&orig_ams_ani_handle_action, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, actionName, actionData, account, type, bag) : nil;
}

static pthread_mutex_t g_ams_erase_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_ams_last_erase[4] = { 0, 0, 0, 0 };

static bool
hakios_ams_local_erase(long type, id account, bool *limited_out)
{
	if (limited_out != NULL) *limited_out = false;
	if (type != 1L && type != 2L) return false;
	uint64_t dsid = (type == 1L) ? hakios_account_dsid(account) : 0ULL;
	if (type == 1L && (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL))) {
		return false;
	}
	int64_t now = (int64_t)time(NULL);
	pthread_mutex_lock(&g_ams_erase_mu);
	if (g_ams_last_erase[type] > 0 && (now - g_ams_last_erase[type]) < 15LL) {
		pthread_mutex_unlock(&g_ams_erase_mu);
		if (limited_out != NULL) *limited_out = true;
		return false;
	}
	g_ams_last_erase[type] = now;
	pthread_mutex_unlock(&g_ams_erase_mu);

	char path[96];
	if (type == 2L) {
		strlcpy(path, "/store/erase", sizeof(path));
	} else {
		snprintf(path, sizeof(path), "/md/erase?dsid=%llu", (unsigned long long)dsid);
	}
	long st = 0;
	(void)hakios_loopback_http("POST", path, NULL, nil, 10, &st);
	if (st == 200) {
		hakios_say("AMSAnisette local erase OK (type=%ld)", type);
		return true;
	}
	return false;
}

static id (*orig_ams_ani_erase)(id, SEL, long, id);
static id
hook_ams_ani_erase(id self, SEL _cmd, long type, id account)
{
	if (type == 1L || type == 2L) {
		bool limited = false;
		if (hakios_ams_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) return retry;
			}
		}
		if (limited) {
			hakios_say("AMSAnisette erase rate-limited (type=%ld)", type);
			return nil;
		}
	}
	id (*fn)(id, SEL, long, id) = __atomic_load_n(&orig_ams_ani_erase, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, type, account) : nil;
}

static id (*orig_ams_ani_sync)(id, SEL, id, long, id, id);
static id
hook_ams_ani_sync(id self, SEL _cmd, id actionData, long type, id account, id bag)
{
	if (type == 1L || type == 2L) {
		bool limited = false;
		if (hakios_ams_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) return retry;
			}
		}
		if (limited) {
			hakios_say("AMSAnisette sync rate-limited (type=%ld)", type);
			return nil;
		}
	}
	id (*fn)(id, SEL, id, long, id, id) = __atomic_load_n(&orig_ams_ani_sync, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, actionData, type, account, bag) : nil;
}

static NSData *(*orig_ams_prov_start)(id, SEL, uint32_t *, NSError *__autoreleasing *);
static NSData *
hook_ams_prov_start(id self, SEL _cmd, uint32_t *outSessionID, NSError *__autoreleasing *error)
{
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	id dataObj = [self respondsToSelector:sel_registerName("data")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("data")) : nil;
	NSData *spim = [dataObj isKindOfClass:[NSData class]] ? (NSData *)dataObj : nil;
	uint64_t dsid = (type == 1L) ? hakios_account_dsid(account) : 0ULL;

	if ((type != 1L && type != 2L) || (type == 1L && dsid == 0ULL) || spim.length == 0) {
		NSData *(*fn)(id, SEL, uint32_t *, NSError *__autoreleasing *) =
		    __atomic_load_n(&orig_ams_prov_start, __ATOMIC_ACQUIRE);
		return fn != NULL ? fn(self, _cmd, outSessionID, error) : nil;
	}

	char path[96];
	if (type == 2L) {
		strlcpy(path, "/store/start", sizeof(path));
	} else {
		snprintf(path, sizeof(path), "/md/start?dsid=%llu", (unsigned long long)dsid);
	}
	long st = 0;
	NSData *resp = hakios_loopback_http("POST", path, "application/octet-stream", spim, 20, &st);
	if (st == 200 && resp.length > 0) {
		id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
		if ([parsed isKindOfClass:[NSDictionary class]]) {
			id sidObj = ((NSDictionary *)parsed)[@"session_id"];
			id cpimB64 = ((NSDictionary *)parsed)[@"cpim"];
			uint32_t sid = [sidObj isKindOfClass:[NSNumber class]] ? [(NSNumber *)sidObj unsignedIntValue] : 0u;
			NSData *cpim = [cpimB64 isKindOfClass:[NSString class]]
			    ? [[NSData alloc] initWithBase64EncodedString:(NSString *)cpimB64
			                                          options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
			if (sid > 0u && cpim.length > 0) {
				if (outSessionID != NULL) *outSessionID = sid;
				if (error != NULL) *error = nil;
				hakios_say("AMSAnisetteProvisionTask start OK (type=%ld sid=%u spim=%lu->cpim=%luB)",
				    type, sid, (unsigned long)spim.length, (unsigned long)cpim.length);
				return cpim;
			}
		}
	}
	hakios_say("AMSAnisetteProvisionTask start FAIL (type=%ld http=%ld)", type, st);
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"hakios anisetted start provisioning failed" }];
	}
	return nil;
}

static BOOL (*orig_ams_prov_finish)(id, SEL, id, uint32_t, NSError *__autoreleasing *);
static BOOL
hook_ams_prov_finish(id self, SEL _cmd, id result, uint32_t sessionID, NSError *__autoreleasing *error)
{
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	uint64_t dsid = (type == 1L) ? hakios_account_dsid(account) : 0ULL;

	if ((type != 1L && type != 2L) || (type == 1L && dsid == 0ULL) || sessionID == 0u) {
		BOOL (*fn)(id, SEL, id, uint32_t, NSError *__autoreleasing *) =
		    __atomic_load_n(&orig_ams_prov_finish, __ATOMIC_ACQUIRE);
		return fn != NULL ? fn(self, _cmd, result, sessionID, error) : NO;
	}

	id obj = (result != nil && [result respondsToSelector:sel_registerName("object")])
	    ? ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("object")) : nil;
	NSDictionary *dict = [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
	id si = dict[@"settingInfo"];
	id tk = dict[@"transportKey"];
	id kb = dict[@"keybag"];

	NSData *kbData = nil;
	if ([kb isKindOfClass:[NSData class]] && [(NSData *)kb length] > 0) {
		kbData = (NSData *)kb;
	} else if ([kb isKindOfClass:[NSString class]] && [(NSString *)kb length] > 0) {
		kbData = [[NSData alloc] initWithBase64EncodedString:(NSString *)kb
		                                             options:NSDataBase64DecodingIgnoreUnknownCharacters];
	}
	if (kbData.length > 0) {
		Class kbCls = objc_getClass("AMSKeybag");
		if (kbCls != Nil) {
			id kbInst = ((id (*)(id, SEL))objc_msgSend)((id)kbCls, sel_registerName("sharedInstance"));
			if (kbInst != nil && [kbInst respondsToSelector:sel_registerName("importKeybagWithData:error:")]) {
				NSError *kbErr = nil;
				(void)((BOOL (*)(id, SEL, id, NSError *__autoreleasing *))objc_msgSend)(
				    kbInst, sel_registerName("importKeybagWithData:error:"), kbData, &kbErr);
			}
		}
	}

	NSString *siStr = [si isKindOfClass:[NSString class]] ? (NSString *)si
	    : ([si isKindOfClass:[NSData class]] ? [(NSData *)si base64EncodedStringWithOptions:0] : nil);
	NSString *tkStr = [tk isKindOfClass:[NSString class]] ? (NSString *)tk
	    : ([tk isKindOfClass:[NSData class]] ? [(NSData *)tk base64EncodedStringWithOptions:0] : nil);
	if (siStr.length == 0 || tkStr.length == 0) {
		hakios_say("AMSAnisetteProvisionTask finish missing settingInfo/transportKey (type=%ld)", type);
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:307
			                         userInfo:@{ NSLocalizedDescriptionKey: @"finish provisioning missing fields" }];
		}
		return NO;
	}

	NSDictionary *payload = @{ @"settingInfo": siStr, @"transportKey": tkStr };
	NSData *jsonBody = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
	char path[128];
	if (type == 2L) {
		snprintf(path, sizeof(path), "/store/finish?session_id=%u", sessionID);
	} else {
		snprintf(path, sizeof(path), "/md/finish?dsid=%llu&session_id=%u", (unsigned long long)dsid, sessionID);
	}
	long st = 0;
	(void)hakios_loopback_http("POST", path, "application/json", jsonBody, 20, &st);
	if (st == 200) {
		if (error != NULL) *error = nil;
		hakios_say("AMSAnisetteProvisionTask finish OK (type=%ld sid=%u)", type, sessionID);
		return YES;
	}
	hakios_say("AMSAnisetteProvisionTask finish FAIL (type=%ld sid=%u http=%ld)", type, sessionID, st);
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"hakios anisetted finish provisioning failed" }];
	}
	return NO;
}

static uint32_t (*orig_ams_fp_ctx)(id, SEL, NSError *__autoreleasing *);
static uint32_t (*orig_kb_fp_ctx)(id, SEL, NSError *__autoreleasing *);
static uint32_t (*orig_kb_fp_ctx_swift)(id, SEL, NSError *__autoreleasing *);

static uint32_t
hook_ams_fp_unavailable(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	(void)self;
	(void)_cmd;
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:505
		                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
	}
	return 0u;
}

static BOOL (*orig_kb_import_div)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_kb_import_div(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd; (void)data;
	if (error != NULL) *error = nil;
	return YES;
}

static id (*orig_kb_sync_acct)(id, SEL, id, uint32_t, NSError *__autoreleasing *);
static id (*orig_kb_sync_legacy)(id, SEL, id, uint32_t, NSError *__autoreleasing *);
static id (*orig_kb_sync_swift)(id, SEL, id, uint32_t, NSError *__autoreleasing *);

static id
hakios_kb_sync_common(id accountID, uint32_t txType, NSError *__autoreleasing *error)
{
	uint64_t dsid = hakios_extract_dsid_obj(accountID);
	if (dsid != 0ULL) {
		char path[160];
		NSString *guid = nil;
		Class devCls = objc_getClass("AMSDevice");
		SEL guidSel = sel_registerName("deviceGUID");
		if (devCls != Nil && [(id)devCls respondsToSelector:guidSel]) {
			id g = ((id (*)(id, SEL))objc_msgSend)((id)devCls, guidSel);
			if ([g isKindOfClass:[NSString class]] && [(NSString *)g length] > 0 && [(NSString *)g length] <= 64) {
				guid = (NSString *)g;
			}
		}
		if (guid != nil) {
			snprintf(path, sizeof(path), "/kbsync?dsid=%llu&hw=%s", (unsigned long long)dsid, guid.UTF8String);
		} else {
			snprintf(path, sizeof(path), "/kbsync?dsid=%llu", (unsigned long long)dsid);
		}
		long st = 0;
		NSData *resp = hakios_loopback_http("GET", path, NULL, nil, 10, &st);
		if (st == 200 && resp.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				id b64 = ((NSDictionary *)parsed)[@"kbsync"];
				if ([b64 isKindOfClass:[NSString class]] && [(NSString *)b64 length] >= 64) {
					NSData *pkt = [[NSData alloc] initWithBase64EncodedString:(NSString *)b64 options:0];
					if (pkt.length >= 64) {
						static int s_kb_ok = 0;
						if (__atomic_add_fetch(&s_kb_ok, 1, __ATOMIC_RELAXED) <= 4) {
							hakios_say("AMSKeybag kbsync OK (tx=%u -> %luB)", txType, (unsigned long)pkt.length);
						}
						if (error != NULL) *error = nil;
						return pkt;
					}
				}
			}
		}
	}
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:505
		                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
	}
	return nil;
}

static id hook_kb_sync_acct(id self, SEL _cmd, id accountID, uint32_t txType, NSError *__autoreleasing *error) {
	(void)self; (void)_cmd;
	return hakios_kb_sync_common(accountID, txType, error);
}
static id hook_kb_sync_legacy(id self, SEL _cmd, id accountID, uint32_t txType, NSError *__autoreleasing *error) {
	(void)self; (void)_cmd;
	return hakios_kb_sync_common(accountID, txType, error);
}
static id hook_kb_sync_swift(id self, SEL _cmd, id accountID, uint32_t txType, NSError *__autoreleasing *error) {
	(void)self; (void)_cmd;
	return hakios_kb_sync_common(accountID, txType, error);
}

static BOOL (*orig_kb_import)(id, SEL, id, NSError *__autoreleasing *);
static BOOL (*orig_kb_import_legacy)(id, SEL, id, NSError *__autoreleasing *);

static BOOL
hook_kb_import_common(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd;
	if ([data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
		static int s_imp_ok = 0;
		if (__atomic_add_fetch(&s_imp_ok, 1, __ATOMIC_RELAXED) <= 4) {
			hakios_say("AMSKeybag importKeybag accepted (%luB)", (unsigned long)[(NSData *)data length]);
		}
		if (error != NULL) *error = nil;
		return YES;
	}
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:505
		                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
	}
	return NO;
}

static BOOL (*orig_ams_remote_signing_cls)(id, SEL);
static BOOL (*orig_ams_remote_signing_enc)(id, SEL);
static BOOL
hook_ams_no_remote_signing(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static NSInteger (*orig_ams_rp_enabled)(id, SEL);
static NSInteger
hook_ams_rp_disabled(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return 0;
}

static id (*orig_ams_should_rp)(id, SEL, id);
static id
hook_ams_should_rp_no(id self, SEL _cmd, id task)
{
	Class promiseCls = objc_getClass("AMSPromise");
	Class boolCls = objc_getClass("AMSBoolean");
	if (promiseCls != Nil && boolCls != Nil) {
		id noObj = ((id (*)(id, SEL, BOOL))objc_msgSend)((id)boolCls, sel_registerName("booleanWithBool:"), NO);
		if (noObj != nil) {
			id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), noObj);
			if (p != nil) {
				return p;
			}
		}
	}
	id (*fn)(id, SEL, id) = __atomic_load_n(&orig_ams_should_rp, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd, task) : nil;
}

static id (*orig_ams_ua_fp_devtype)(id, SEL);
static id
hook_ams_ua_fp_devtype(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	/* In accountsd/Preferences, returning nil avoids FairPlay -42184 while preserving
	 * the authentic Accounts/iOS User-Agent (matches AppleMediaServices fallback). */
	if (g_is_accountsd || g_is_preferences) {
		return nil;
	}
	return @"2";
}

#define HAKIOS_AUTH_NATIVE_MODE_PATH "/private/var/hakios_sapd/auth_native_mode.txt"

/* Read optional override: "fast" (default), "itunes-ua", or "off". */
static int
hakios_auth_native_mode(void)
{
	char buf[64];
	int fd = open(HAKIOS_AUTH_NATIVE_MODE_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return (errno == ENOENT) ? 1 : 0; /* default fast when absent */
	}
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return 0;
	buf[n] = '\0';
	char *p = buf;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	char *e = p;
	while (*e != '\0' && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n' && *e != '#') e++;
	*e = '\0';
	if (strcasecmp(p, "fast") == 0) return 1;
	if (strcasecmp(p, "itunes-ua") == 0) return 2;
	return 0;
}

static id
hakios_rewrite_accountsd_auth_request(id req, bool *rewrittenOut)
{
	if (rewrittenOut != NULL) *rewrittenOut = false;
	if (!g_is_accountsd || ![req isKindOfClass:[NSURLRequest class]]) return req;
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *url = urlReq.URL;
	if (url == nil || url.host == nil || url.path == nil || urlReq.HTTPMethod == nil) return req;
	if (strcasecmp(urlReq.HTTPMethod.UTF8String, "POST") != 0 ||
	    strcasecmp(url.host.UTF8String, "auth.itunes.apple.com") != 0 ||
	    strcmp(url.path.UTF8String, "/auth/v1/native") != 0) {
		return req;
	}
	char aniUrl[256];
	if (!hakios_read_anisette_url(aniUrl, sizeof(aniUrl))) return req;
	int mode = hakios_auth_native_mode();
	if (mode == 1) {
		NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
		if (comps == nil) return req;
		comps.path = @"/auth/v1/native/fast";
		NSURL *newURL = comps.URL;
		if (newURL == nil) return req;
		NSMutableURLRequest *mreq = [urlReq mutableCopy];
		if (mreq == nil) return req;
		mreq.URL = newURL;
		if (rewrittenOut != NULL) *rewrittenOut = true;
		hakios_say("auth_native rewrite: /auth/v1/native -> /auth/v1/native/fast");
		return mreq;
	}
	if (mode == 2) {
		NSMutableURLRequest *mreq = [urlReq mutableCopy];
		if (mreq == nil) return req;
		[mreq setValue:@"iTunes/12.13 (Macintosh; OS X 14.5)" forHTTPHeaderField:@"User-Agent"];
		if (rewrittenOut != NULL) *rewrittenOut = true;
		hakios_say("auth_native rewrite: /auth/v1/native ua=iTunes/12.13");
		return mreq;
	}
	return req;
}

static void
hakios_log_ams_auth_result(const char *path, id result, id error)
{
	const char *errDom = "-";
	long errCode = 0;
	if ([error isKindOfClass:[NSError class]]) {
		NSError *e = (NSError *)error;
		errDom = e.domain ? e.domain.UTF8String : "?";
		errCode = (long)e.code;
	}
	long httpStatus = 0;
	NSDictionary *d = nil;
	if (result != nil) {
		if ([result respondsToSelector:sel_registerName("response")]) {
			id resp = ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("response"));
			if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
				httpStatus = (long)((NSHTTPURLResponse *)resp).statusCode;
			}
		}
		if ([result respondsToSelector:sel_registerName("object")]) {
			id obj = ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("object"));
			if ([obj isKindOfClass:[NSDictionary class]]) {
				d = (NSDictionary *)obj;
			}
		}
		if (d == nil && [result respondsToSelector:sel_registerName("data")]) {
			id data = ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
			if ([data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
				id p = [NSPropertyListSerialization propertyListWithData:(NSData *)data
				    options:0 format:NULL error:nil];
				if (![p isKindOfClass:[NSDictionary class]]) {
					p = [NSJSONSerialization JSONObjectWithData:(NSData *)data options:0 error:nil];
				}
				if ([p isKindOfClass:[NSDictionary class]]) {
					d = (NSDictionary *)p;
				}
			}
		}
	}
	if (d != nil) {
		id ft = d[@"failureType"];
		id st = d[@"status"];
		id ma = d[@"m-allowed"];
		id dsid = d[@"dsPersonId"] ?: ([d[@"accountInfo"] isKindOfClass:[NSDictionary class]] ? d[@"accountInfo"][@"dsPersonId"] : nil);
		id dlg = d[@"dialog"];
		id ptk = d[@"passwordToken"];
		id rcpt = d[@"receipt"] ?: d[@"appReceipt"];
		hakios_say("AMSURLDone %s http=%ld err=%s:%ld failureType=%s status=%s m_allowed=%s hasDsid=%d hasPwdTok=%d hasRcpt=%d hasDialog=%d keys=%lu",
		    path ? path : "", httpStatus, errDom, errCode,
		    ft != nil ? [[ft description] UTF8String] : "-",
		    st != nil ? [[st description] UTF8String] : "-",
		    ma != nil ? [[ma description] UTF8String] : "-",
		    dsid != nil ? 1 : 0, ptk != nil ? 1 : 0, rcpt != nil ? 1 : 0, dlg != nil ? 1 : 0,
		    (unsigned long)[d count]);
	} else {
		hakios_say("AMSURLDone %s http=%ld err=%s:%ld dict=0",
		    path ? path : "", httpStatus, errDom, errCode);
	}
}

/* accountsd / storekitd AMSURLSession diagnostics + accountsd legacy SAP v200 /auth/v1/native/fast rewrite */
static void (*orig_ams_sess_create)(id, SEL, id, unsigned long long, id, id, id);
static void
hook_ams_sess_create(id self, SEL _cmd, id req, unsigned long long sp, id activity, id h1, id h2)
{
	id effReq = req;
	id effH2 = h2;
	bool is_storekitd = (strcmp(g_proc, "storekitd") == 0);
	if ((g_is_accountsd || is_storekitd) && [req isKindOfClass:[NSURLRequest class]]) {
		bool rewrote = false;
		if (g_is_accountsd) {
			effReq = hakios_rewrite_accountsd_auth_request(req, &rewrote);
		}
		NSURLRequest *urlReq = (NSURLRequest *)effReq;
		NSURL *url = urlReq.URL;
		NSString *host = url.host;
		NSString *path = url.path;
		if (host != nil && ([host hasSuffix:@"itunes.apple.com"] || [host hasSuffix:@"apps.apple.com"])) {
			bool hasAmd = [urlReq valueForHTTPHeaderField:@"X-Apple-AMD"] != nil;
			bool hasMd = [urlReq valueForHTTPHeaderField:@"X-Apple-MD"] != nil;
			bool hasSig = [urlReq valueForHTTPHeaderField:@"X-Apple-ActionSignature"] != nil;
			bool hasGs = [urlReq valueForHTTPHeaderField:@"X-Apple-GS-Token"] != nil;
			bool hasXtok = [urlReq valueForHTTPHeaderField:@"X-Token"] != nil;
			bool hasDsid = [urlReq valueForHTTPHeaderField:@"X-DSID"] != nil ||
			               [urlReq valueForHTTPHeaderField:@"X-Dsid"] != nil;
			hakios_say("AMSURLSession %s %s%s (amd=%d md=%d sig=%d gs=%d xtok=%d dsid=%d)",
			    urlReq.HTTPMethod ? urlReq.HTTPMethod.UTF8String : "?",
			    host.UTF8String, path ? path.UTF8String : "",
			    hasAmd ? 1 : 0, hasMd ? 1 : 0, hasSig ? 1 : 0, hasGs ? 1 : 0,
			    hasXtok ? 1 : 0, hasDsid ? 1 : 0);
			bool trace_done = (g_is_accountsd && [host isEqualToString:@"auth.itunes.apple.com"]) ||
			                  (is_storekitd && ([host isEqualToString:@"mzstorekit.itunes.apple.com"] ||
			                                    [host isEqualToString:@"inappcheck.itunes.apple.com"] ||
			                                    [host hasSuffix:@"buy.itunes.apple.com"]));
			if (trace_done && h2 != nil) {
				NSString *pathCopy = [path copy];
				void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
				effH2 = [^(id result, id error) {
					hakios_log_ams_auth_result(pathCopy ? pathCopy.UTF8String : "", result, error);
					origDone(result, error);
				} copy];
			}
		}
	}
	void (*fn)(id, SEL, id, unsigned long long, id, id, id) =
	    __atomic_load_n(&orig_ams_sess_create, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, effReq, sp, activity, h1, effH2);
}

static id (*orig_ams_res_object)(id, SEL);
static id
hook_ams_res_object(id self, SEL _cmd)
{
	id (*fn)(id, SEL) = __atomic_load_n(&orig_ams_res_object, __ATOMIC_ACQUIRE);
	id obj = fn != NULL ? fn(self, _cmd) : nil;
	if (g_is_accountsd && [obj isKindOfClass:[NSDictionary class]]) {
		id resp = [self respondsToSelector:sel_registerName("response")]
		    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("response")) : nil;
		NSURL *url = [resp isKindOfClass:[NSURLResponse class]] ? ((NSURLResponse *)resp).URL : nil;
		if (url != nil && url.host != nil && [url.host isEqualToString:@"auth.itunes.apple.com"]) {
			static uintptr_t s_last_logged = 0;
			uintptr_t cur = (uintptr_t)(__bridge void *)self;
			if (cur != s_last_logged) {
				s_last_logged = cur;
				NSDictionary *d = (NSDictionary *)obj;
				id ft = d[@"failureType"];
				id st = d[@"status"];
				id ma = d[@"m-allowed"];
				id dsid = d[@"dsPersonId"] ?: d[@"accountInfo"][@"dsPersonId"];
				id dlg = d[@"dialog"];
				hakios_say("AMSURLResult %s failureType=%s status=%s m_allowed=%s hasDsid=%d hasDialog=%d",
				    url.path ? url.path.UTF8String : "",
				    ft != nil ? [[ft description] UTF8String] : "-",
				    st != nil ? [[st description] UTF8String] : "-",
				    ma != nil ? [[ma description] UTF8String] : "-",
				    dsid != nil ? 1 : 0, dlg != nil ? 1 : 0);
			}
		}
	}
	return obj;
}

static void (*orig_ams_sess_resp)(id, SEL, id, id, id, id);
static void
hook_ams_sess_resp(id self, SEL _cmd, id session, id task, id response, id completion)
{
	if (g_is_accountsd && [response isKindOfClass:[NSHTTPURLResponse class]]) {
		NSHTTPURLResponse *hr = (NSHTTPURLResponse *)response;
		NSURL *url = hr.URL;
		NSString *host = url.host;
		if (host != nil && ([host hasSuffix:@"itunes.apple.com"] || [host hasSuffix:@"apps.apple.com"])) {
			id act = hr.allHeaderFields[@"X-Apple-ActionName"] ?: hr.allHeaderFields[@"x-apple-actionname"];
			const char *actStr = [act isKindOfClass:[NSString class]] ? [(NSString *)act UTF8String] : "-";
			hakios_say("AMSURLSession resp %s%s http=%ld action=%s",
			    host.UTF8String, url.path ? url.path.UTF8String : "",
			    (long)hr.statusCode, actStr ? actStr : "-");
		}
	}
	void (*fn)(id, SEL, id, id, id, id) = __atomic_load_n(&orig_ams_sess_resp, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, session, task, response, completion);
}

/* Guard bootstrap_look_up3 against dead com.apple.fairplayd* in Preferences/accountsd/amsengagementd
 * (processes that do not run inject_store.m's hook_no_fairplayd). */
typedef void (*hakios_mshook_fn)(void *, void *, void **);
typedef kern_return_t (*hakios_bs_lookup3_fn)(mach_port_t, const char *, mach_port_t *, pid_t,
    const unsigned char *, uint64_t);
static hakios_bs_lookup3_fn orig_bs_lookup3 = NULL;
static _Thread_local bool t_in_bs_lookup3 = false;

static kern_return_t
hook_bs_lookup3_fp(mach_port_t bp, const char *name, mach_port_t *sp, pid_t pid,
    const unsigned char *instance, uint64_t flags)
{
	if (!t_in_bs_lookup3 && name != NULL &&
	    ((strncmp(name, "com.apple.fairplayd", 19) == 0 && (name[19] == '\0' || name[19] == '.')) ||
	     strcmp(name, "com.apple.unfreed") == 0)) {
		t_in_bs_lookup3 = true;
		static int s_fp_refused = 0;
		if (__atomic_add_fetch(&s_fp_refused, 1, __ATOMIC_RELAXED) <= 8) {
			hakios_say("refused %s lookup (no fairplayd)", name);
		}
		t_in_bs_lookup3 = false;
		if (sp != NULL) *sp = MACH_PORT_NULL;
		return 1102; /* BOOTSTRAP_UNKNOWN_SERVICE */
	}
	hakios_bs_lookup3_fn fn = __atomic_load_n(&orig_bs_lookup3, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(bp, name, sp, pid, instance, flags) : 1102;
}

static void
hakios_install_fairplayd_guard(void)
{
	static bool s_done = false;
	if (s_done) return;
	s_done = true;

	void *sub = dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_NOW);
	if (sub == NULL) {
		sub = dlopen("/var/jb/Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate", RTLD_NOW);
	}
	hakios_mshook_fn mshook = sub != NULL ? (hakios_mshook_fn)dlsym(sub, "MSHookFunction") : NULL;
	void *sym = dlsym(RTLD_DEFAULT, "bootstrap_look_up3");
	if (mshook != NULL && sym != NULL) {
		mshook(sym, (void *)hook_bs_lookup3_fp, (void **)&orig_bs_lookup3);
		hakios_say("fairplayd bootstrap_look_up3 guard armed");
	}
}

/* Optional media FairPlay guards. Native service plists and launchd's disabled.plist are
 * evaluated together; the interpositions stay inert unless apple_auth/apple_fp_guard opts in. */
static int g_fp_disk_cache = 0;
static bool g_fp_ipc_active = false;

typedef CFMutableDictionaryRef (*hakios_io_matching_fn_t)(const char *name);
typedef uint32_t (*hakios_io_get_svc_fn_t)(uint32_t main_port, CFDictionaryRef matching);
typedef int (*hakios_io_release_fn_t)(uint32_t obj);

static int
hakios_iokit_service_exists(
    hakios_io_matching_fn_t fn_matching,
    hakios_io_get_svc_fn_t fn_get_svc,
    hakios_io_release_fn_t fn_release,
    const char *class_name)
{
	CFMutableDictionaryRef dict = fn_matching(class_name);
	if (dict == NULL) return -1;
	uint32_t svc = fn_get_svc(0u, dict);
	if (svc != 0u) {
		(void)fn_release(svc);
		return 1;
	}
	return 0;
}

static rw_fp_hw_probe_t
hakios_fp_probe_apple_hw_iokit(void)
{
	void *iok = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
	void *sym_handle = iok != NULL ? iok : RTLD_DEFAULT;
	hakios_io_matching_fn_t fn_matching = (hakios_io_matching_fn_t)dlsym(sym_handle, "IOServiceMatching");
	hakios_io_get_svc_fn_t fn_get_svc =
	    (hakios_io_get_svc_fn_t)dlsym(sym_handle, "IOServiceGetMatchingService");
	hakios_io_release_fn_t fn_release = (hakios_io_release_fn_t)dlsym(sym_handle, "IOObjectRelease");
	if (fn_matching == NULL || fn_get_svc == NULL || fn_release == NULL) {
		return RW_FP_HW_PROBE_INDETERMINATE;
	}
	int has_res = hakios_iokit_service_exists(fn_matching, fn_get_svc, fn_release, "IOResources");
	if (has_res <= 0) return rw_fp_classify_hw_iokit(has_res, 0, 0);
	int has_sep = hakios_iokit_service_exists(fn_matching, fn_get_svc, fn_release, "AppleSEPManager");
	if (has_sep <= 0) return rw_fp_classify_hw_iokit(has_res, has_sep, 0);
	int has_fp = hakios_iokit_service_exists(fn_matching, fn_get_svc, fn_release,
	    "com_apple_driver_FairPlayIOKit");
	if (has_fp == 0) {
		has_fp = hakios_iokit_service_exists(fn_matching, fn_get_svc, fn_release, "FairPlayIOKit");
	}
	return rw_fp_classify_hw_iokit(has_res, has_sep, has_fp);
}

static bool
hakios_fp_daemons_present(void)
{
	int cached = __atomic_load_n(&g_fp_disk_cache, __ATOMIC_ACQUIRE);
	if (cached != 0) return cached > 0;
	const char *fp_env = getenv("UNIXNU_FP_INTERPOSE");
	if (!rw_fp_native_daemon_available(fp_env, RW_FP_HW_PROBE_PRESENT, false, true)) {
		__atomic_store_n(&g_fp_disk_cache, -1, __ATOMIC_RELEASE);
		return false;
	}
	rw_fp_hw_probe_t hw_probe = hakios_fp_probe_apple_hw_iokit();
	if (!rw_fp_native_daemon_available(fp_env, hw_probe, false, true)) {
		__atomic_store_n(&g_fp_disk_cache, -1, __ATOMIC_RELEASE);
		return false;
	}
	bool has_fp_dev = access("/dev/unixnu_fp", F_OK) == 0;
	if (!rw_fp_native_daemon_available(fp_env, hw_probe, has_fp_dev, true)) {
		__atomic_store_n(&g_fp_disk_cache, -1, __ATOMIC_RELEASE);
		return false;
	}
	static const char *const paths[] = {
		"/System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist",
		"/System/Library/LaunchDaemons/com.apple.fairplayd.A2.plist",
		"/System/Library/LaunchDaemons/com.apple.fairplayd.plist",
		"/System/Library/LaunchDaemons/com.apple.fairplayd.H2.dev.plist",
	};
	static const char *const labels[] = {
		"com.apple.fairplayd.H2", "com.apple.fairplayd.A2",
		"com.apple.fairplayd", "com.apple.fairplayd.H2.dev",
	};
	bool exists[4] = { false, false, false, false };
	bool any = false;
	for (size_t i = 0; i < 4; i++) {
		exists[i] = access(paths[i], F_OK) == 0;
		any = any || exists[i];
	}
	bool found = false;
	if (any) {
		uint8_t stack_buf[8192];
		uint8_t *heap_buf = NULL;
		const uint8_t *disabled = NULL;
		size_t disabled_len = 0;
		int fd = hakios_open_retry(RW_LAUNCHD_DISABLED_PLIST_PATH,
		    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		if (fd >= 0) {
			struct stat st;
			if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
			    (uint64_t)st.st_size <= RW_LAUNCHD_DISABLED_PLIST_MAX_BYTES) {
				size_t target = (size_t)st.st_size;
				uint8_t *dst = target <= sizeof(stack_buf) ? stack_buf : (uint8_t *)malloc(target);
				heap_buf = dst == stack_buf ? NULL : dst;
				if (dst != NULL) {
					size_t got = 0;
					while (got < target) {
						ssize_t n = read(fd, dst + got, target - got);
						if (n < 0 && errno == EINTR) continue;
						if (n <= 0) break;
						got += (size_t)n;
					}
					if (got == target) {
						disabled = dst;
						disabled_len = got;
					}
				}
			}
			close(fd);
		}
		found = rw_fp_daemons_effective_present(exists, labels, 4, disabled, disabled_len);
		free(heap_buf);
	}
	found = rw_fp_native_daemon_available(fp_env, hw_probe, has_fp_dev, found);
	__atomic_store_n(&g_fp_disk_cache, found ? 1 : -1, __ATOMIC_RELEASE);
	return found;
}

__attribute__((visibility("default"))) bool
hakios_fp_native_daemon_available(void)
{
	return hakios_fp_daemons_present();
}

static bool
hakios_fp_service_name(const char *name)
{
	return name != NULL &&
	       ((strncmp(name, "com.apple.fairplayd", 19) == 0 &&
	         (name[19] == '\0' || name[19] == '.')) || strcmp(name, "com.apple.unfreed") == 0);
}

static kern_return_t
hook_fp_bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *sp)
{
	if (__atomic_load_n(&g_fp_ipc_active, __ATOMIC_ACQUIRE) && hakios_fp_service_name(name)) {
		if (sp != NULL) *sp = MACH_PORT_NULL;
		return 1102;
	}
	return bootstrap_look_up(bp, name, sp);
}

static kern_return_t
hook_fp_bootstrap_look_up2(mach_port_t bp, const char *name, mach_port_t *sp, pid_t pid, uint64_t flags)
{
	if (__atomic_load_n(&g_fp_ipc_active, __ATOMIC_ACQUIRE) && hakios_fp_service_name(name)) {
		if (sp != NULL) *sp = MACH_PORT_NULL;
		return 1102;
	}
	return bootstrap_look_up2(bp, name, sp, pid, flags);
}

typedef id (*hakios_xpc_init_mach_fn_t)(__attribute__((ns_consumed)) id, SEL, id, NSUInteger)
    __attribute__((ns_returns_retained));
typedef id (*hakios_xpc_init_ep_fn_t)(__attribute__((ns_consumed)) id, SEL, id)
    __attribute__((ns_returns_retained));
static hakios_xpc_init_mach_fn_t orig_fp_xpc_init_mach = NULL;

__attribute__((ns_returns_retained))
static id
hook_fp_xpc_init_mach(__attribute__((ns_consumed)) id self, SEL _cmd, id serviceName, NSUInteger options)
{
	hakios_xpc_init_mach_fn_t orig_fn = __atomic_load_n(&orig_fp_xpc_init_mach, __ATOMIC_ACQUIRE);
	const char *svc = [serviceName isKindOfClass:[NSString class]] ? [(NSString *)serviceName UTF8String] : NULL;
	if (__atomic_load_n(&g_fp_ipc_active, __ATOMIC_ACQUIRE) && hakios_fp_service_name(svc)) {
		Class listenerCls = objc_getClass("NSXPCListener");
		SEL s_anon = sel_registerName("anonymousListener");
		SEL s_ep = sel_registerName("endpoint");
		SEL s_init_ep = sel_registerName("initWithListenerEndpoint:");
		if (listenerCls != Nil && [(id)listenerCls respondsToSelector:s_anon] &&
		    [self respondsToSelector:s_init_ep]) {
			id listener = ((id (*)(id, SEL))objc_msgSend)((id)listenerCls, s_anon);
			id ep = (listener != nil && [listener respondsToSelector:s_ep])
			    ? ((id (*)(id, SEL))objc_msgSend)(listener, s_ep) : nil;
			if (ep != nil) {
				id conn = ((hakios_xpc_init_ep_fn_t)objc_msgSend)(self, s_init_ep, ep);
				rw_fp_finalize_dead_nsxpc(listener, conn);
				return conn;
			}
			if (listener != nil) rw_fp_finalize_dead_nsxpc(listener, nil);
		}
	}
	return orig_fn != NULL ? orig_fn(self, _cmd, serviceName, options) : nil;
}

static _Thread_local unsigned t_in_fp_xpc_create = 0u;

static xpc_connection_t
hook_fp_xpc_create_mach(const char *name, dispatch_queue_t targetq, uint64_t flags)
{
	if (t_in_fp_xpc_create == 0u && __atomic_load_n(&g_fp_ipc_active, __ATOMIC_ACQUIRE) &&
	    hakios_fp_service_name(name)) {
		t_in_fp_xpc_create++;
		xpc_connection_t client = rw_fp_create_dead_xpc_client();
		t_in_fp_xpc_create--;
		if (client != NULL) return client;
	}
	return xpc_connection_create_mach_service(name, targetq, flags);
}

HAKIOS_DYLD_INTERPOSE(hook_fp_bootstrap_look_up, bootstrap_look_up);
HAKIOS_DYLD_INTERPOSE(hook_fp_bootstrap_look_up2, bootstrap_look_up2);
HAKIOS_DYLD_INTERPOSE(hook_fp_xpc_create_mach, xpc_connection_create_mach_service);

static void
install_fp_ipc_hooks(void)
{
	if (!g_fp_active || hakios_fp_daemons_present()) return;
	__atomic_store_n(&g_fp_ipc_active, true, __ATOMIC_RELEASE);
}

static NSError *
hakios_fp_unavailable_error(void)
{
	return [NSError errorWithDomain:@"SSVFairPlayErrorDomain" code:-1
	    userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay service unavailable" }];
}

static BOOL (*orig_fp_kb_import_div)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_fp_kb_import_div(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd; (void)data;
	if (error != NULL) *error = hakios_fp_unavailable_error();
	return NO;
}

static id (*orig_fp_ss_devtype)(id, SEL);
static id
hook_fp_ss_devtype(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return nil;
}

static void (*orig_fp_sub_enum)(id, SEL, id);
static void
hook_fp_sub_enum(id self, SEL _cmd, id block)
{
	(void)self; (void)_cmd; (void)block;
}

static id (*orig_fp_sub_status)(id, SEL, unsigned long long);
static id
hook_fp_sub_status(id self, SEL _cmd, unsigned long long accountUID)
{
	(void)self; (void)_cmd; (void)accountUID;
	return nil;
}

static BOOL (*orig_fp_sub_stop)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_fp_sub_stop(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd;
	if (error != NULL) *error = hakios_fp_unavailable_error();
	return NO;
}

static BOOL (*orig_fp_sub_import1)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_fp_sub_import1(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd; (void)data;
	if (error != NULL) *error = hakios_fp_unavailable_error();
	return NO;
}

static BOOL (*orig_fp_sub_import2)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_fp_sub_import2(id self, SEL _cmd, id data, id lease, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd; (void)data; (void)lease;
	if (error != NULL) *error = hakios_fp_unavailable_error();
	return NO;
}

static BOOL (*orig_fp_sub_genbag)(id, SEL, unsigned long long, unsigned int, id,
    NSData *__autoreleasing *, NSError *__autoreleasing *);
static BOOL
hook_fp_sub_genbag(id self, SEL _cmd, unsigned long long accountUID, unsigned int txType,
    id machineIDData, NSData *__autoreleasing *outBagData, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd; (void)accountUID; (void)txType; (void)machineIDData;
	if (outBagData != NULL) *outBagData = nil;
	if (error != NULL) *error = hakios_fp_unavailable_error();
	return NO;
}

typedef id (*hakios_fp_sap_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger)
    __attribute__((ns_returns_retained));
static hakios_fp_sap_init_fn_t orig_fp_sap_ctx_init;
__attribute__((ns_returns_retained)) static id
hook_fp_sap_ctx_init(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger version)
{
	(void)self; (void)_cmd; (void)version;
	return nil;
}

static id (*orig_fp_ssv_sig)(id, SEL, id, NSError *__autoreleasing *);
static id (*orig_fp_ssv_isig)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_ssv_signature(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd; (void)data;
	if (error != NULL) *error = hakios_fp_unavailable_error();
	return nil;
}

static void (*orig_fp_ssv_sign_comp)(id, SEL, id, void (^)(NSData *, NSError *));
static void
hook_fp_ssv_sign_comp(id self, SEL _cmd, id data, void (^completion)(NSData *, NSError *))
{
	(void)self; (void)_cmd; (void)data;
	if (completion == nil) return;
	void (^cb)(NSData *, NSError *) = [completion copy];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		cb(nil, hakios_fp_unavailable_error());
	});
}

static BOOL (*orig_fp_ssv_primed)(id, SEL);
static BOOL
hook_fp_ssv_primed(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static id (*orig_fp_ua_type)(id, SEL);
static id
hook_fp_ua_type(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return nil;
}

static void
install_fp_guard_hooks(void)
{
	if (!g_fp_active || hakios_fp_daemons_present()) return;
	(void)hakios_swizzle_method("NSXPCConnection", "initWithMachServiceName:options:", false,
	    (IMP)hook_fp_xpc_init_mach, (IMP *)&orig_fp_xpc_init_mach);
	(void)hakios_swizzle_method("AMSFairPlayContext", "fairplayContextIDWithError:", false,
	    (IMP)hook_ams_fp_unavailable, (IMP *)&orig_ams_fp_ctx);
	(void)hakios_swizzle_method("AMSKeybag", "fairplayContextWithError:", false,
	    (IMP)hook_ams_fp_unavailable, (IMP *)&orig_kb_fp_ctx);
	(void)hakios_swizzle_method("AMSKeybag", "fairplayContextWithErrorForSwift:", false,
	    (IMP)hook_ams_fp_unavailable, (IMP *)&orig_kb_fp_ctx_swift);
	(void)hakios_swizzle_method("AMSKeybag", "importDiversityBagWithData:error:", false,
	    (IMP)hook_fp_kb_import_div, (IMP *)&orig_fp_kb_import_div);
	(void)hakios_swizzle_method("SSDevice", "_fairPlayDeviceTypeString", false,
	    (IMP)hook_fp_ss_devtype, (IMP *)&orig_fp_ss_devtype);
	(void)hakios_swizzle_method("SSVFairPlaySubscriptionController", "_enumerateSubscriptionInfoUsingBlock:",
	    false, (IMP)hook_fp_sub_enum, (IMP *)&orig_fp_sub_enum);
	(void)hakios_swizzle_method("SSVFairPlaySubscriptionController", "subscriptionStatusForAccountUniqueIdentifier:",
	    false, (IMP)hook_fp_sub_status, (IMP *)&orig_fp_sub_status);
	(void)hakios_swizzle_method("SSVFairPlaySubscriptionController", "stopSubscriptionLease:",
	    false, (IMP)hook_fp_sub_stop, (IMP *)&orig_fp_sub_stop);
	(void)hakios_swizzle_method("SSVFairPlaySubscriptionController", "importSubscriptionKeyBagData:returningError:",
	    false, (IMP)hook_fp_sub_import1, (IMP *)&orig_fp_sub_import1);
	(void)hakios_swizzle_method("SSVFairPlaySubscriptionController",
	    "importSubscriptionKeyBagData:leaseInfoData:returningError:", false,
	    (IMP)hook_fp_sub_import2, (IMP *)&orig_fp_sub_import2);
	(void)hakios_swizzle_method("SSVFairPlaySubscriptionController",
	    "generateSubscriptionBagRequestWithAccountUniqueIdentifier:transactionType:machineIDData:returningSubscriptionBagData:error:",
	    false, (IMP)hook_fp_sub_genbag, (IMP *)&orig_fp_sub_genbag);
	(void)hakios_swizzle_method("SSVFairPlaySAPContext", "initWithSAPVersion:", false,
	    (IMP)hook_fp_sap_ctx_init, (IMP *)&orig_fp_sap_ctx_init);
	(void)hakios_swizzle_method("SSVFairPlaySAPSession", "signatureWithData:error:", false,
	    (IMP)hook_fp_ssv_signature, (IMP *)&orig_fp_ssv_sig);
	(void)hakios_swizzle_method("SSVFairPlaySAPSession", "_signData:error:", false,
	    (IMP)hook_fp_ssv_signature, (IMP *)&orig_fp_ssv_isig);
	(void)hakios_swizzle_method("SSVFairPlaySAPSession", "signData:completionBlock:", false,
	    (IMP)hook_fp_ssv_sign_comp, (IMP *)&orig_fp_ssv_sign_comp);
	(void)hakios_swizzle_method("SSVFairPlaySAPSession", "primed", false,
	    (IMP)hook_fp_ssv_primed, (IMP *)&orig_fp_ssv_primed);
	(void)hakios_swizzle_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType", false,
	    (IMP)hook_fp_ua_type, (IMP *)&orig_fp_ua_type);
}

static void
hakios_ensure_mescal_hooked(void)
{
	static void (*fn)(void) = NULL;
	static bool looked_up = false;
	if (!looked_up) {
		looked_up = true;
		fn = (void (*)(void))dlsym(RTLD_DEFAULT, "hakios_mescal_ensure_hooked");
	}
	if (fn != NULL) {
		fn();
	}
}

static void
install_ams_store_hooks(void)
{
	static bool s_logged_ams = false;
	int cnt = 0;
	if (objc_getClass("AMSAnisette") != Nil) {
		hakios_ensure_mescal_hooked();
		cnt += hakios_swizzle_method("AMSAnisette", "_headersForRequest:account:type:",
		    true, (IMP)hook_ams_ani_ihdrs, (IMP *)&orig_ams_ani_ihdrs) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSAnisette", "_handleActionName:actionData:account:type:bag:",
		    true, (IMP)hook_ams_ani_handle_action, (IMP *)&orig_ams_ani_handle_action) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSAnisette", "_eraseProvisioningForType:account:",
		    true, (IMP)hook_ams_ani_erase, (IMP *)&orig_ams_ani_erase) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSAnisette", "_syncMachineWithActionData:type:account:bag:",
		    true, (IMP)hook_ams_ani_sync, (IMP *)&orig_ams_ani_sync) ? 1 : 0;
	}
	if (objc_getClass("AMSAnisetteProvisionTask") != Nil) {
		cnt += hakios_swizzle_method("AMSAnisetteProvisionTask", "_startProvisioningWithOutputSessionID:error:",
		    false, (IMP)hook_ams_prov_start, (IMP *)&orig_ams_prov_start) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSAnisetteProvisionTask", "_processFinishProvisioningResult:sessionID:error:",
		    false, (IMP)hook_ams_prov_finish, (IMP *)&orig_ams_prov_finish) ? 1 : 0;
	}
	if (objc_getClass("AMSFairPlayContext") != Nil) {
		cnt += hakios_swizzle_method("AMSFairPlayContext", "fairplayContextIDWithError:",
		    false, (IMP)hook_ams_fp_unavailable, (IMP *)&orig_ams_fp_ctx) ? 1 : 0;
	}
	if (objc_getClass("AMSKeybag") != Nil) {
		cnt += hakios_swizzle_method("AMSKeybag", "fairplayContextWithError:",
		    false, (IMP)hook_ams_fp_unavailable, (IMP *)&orig_kb_fp_ctx) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSKeybag", "fairplayContextWithErrorForSwift:",
		    false, (IMP)hook_ams_fp_unavailable, (IMP *)&orig_kb_fp_ctx_swift) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSKeybag", "importDiversityBagWithData:error:",
		    false, (IMP)hook_kb_import_div, (IMP *)&orig_kb_import_div) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSKeybag", "keybagSyncDataWithAccountID:transactionType:error:",
		    false, (IMP)hook_kb_sync_acct, (IMP *)&orig_kb_sync_acct) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSKeybag", "keybagSyncData:transactionType:outError:",
		    false, (IMP)hook_kb_sync_legacy, (IMP *)&orig_kb_sync_legacy) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSKeybag", "keybagSyncDataWithAccountID:transactionType:errorForSwift:",
		    false, (IMP)hook_kb_sync_swift, (IMP *)&orig_kb_sync_swift) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSKeybag", "importKeybagWithData:error:",
		    false, (IMP)hook_kb_import_common, (IMP *)&orig_kb_import) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSKeybag", "importKeybagData:outError:",
		    false, (IMP)hook_kb_import_common, (IMP *)&orig_kb_import_legacy) ? 1 : 0;
	}
	if (objc_getClass("AMSDefaults") != Nil) {
		cnt += hakios_swizzle_method("AMSDefaults", "enableRemoteSecuritySigning",
		    true, (IMP)hook_ams_no_remote_signing, (IMP *)&orig_ams_remote_signing_cls) ? 1 : 0;
		cnt += hakios_swizzle_method("AMSDefaults", "reversePushEnabled",
		    true, (IMP)hook_ams_rp_disabled, (IMP *)&orig_ams_rp_enabled) ? 1 : 0;
	}
	if (objc_getClass("AMSURLRequestEncoder") != Nil) {
		cnt += hakios_swizzle_method("AMSURLRequestEncoder", "enableRemoteSecuritySigning",
		    false, (IMP)hook_ams_no_remote_signing, (IMP *)&orig_ams_remote_signing_enc) ? 1 : 0;
	}
	if (objc_getClass("AMSURLProtocolHandler") != Nil) {
		cnt += hakios_swizzle_method("AMSURLProtocolHandler", "shouldEnableReversePushForTask:",
		    false, (IMP)hook_ams_should_rp_no, (IMP *)&orig_ams_should_rp) ? 1 : 0;
	}
	/* Only replace AMSUserAgent._sharedComponentFairPlayDeviceType in procs inject_store.m doesn't hook */
	if ((g_is_preferences || g_is_accountsd || strcmp(g_proc, "itunesstored") == 0 ||
	     strcmp(g_proc, "amsengagementd") == 0) && objc_getClass("AMSUserAgent") != Nil) {
		cnt += hakios_swizzle_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType",
		    false, (IMP)hook_ams_ua_fp_devtype, (IMP *)&orig_ams_ua_fp_devtype) ? 1 : 0;
	}
	if ((g_is_accountsd || strcmp(g_proc, "storekitd") == 0) && objc_getClass("AMSURLSession") != Nil) {
		cnt += hakios_swizzle_method("AMSURLSession",
		    "createDataTaskWithRequest:signpostID:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:",
		    false, (IMP)hook_ams_sess_create, (IMP *)&orig_ams_sess_create) ? 1 : 0;
		if (g_is_accountsd) {
			cnt += hakios_swizzle_method("AMSURLSession",
			    "URLSession:dataTask:didReceiveResponse:completionHandler:",
			    false, (IMP)hook_ams_sess_resp, (IMP *)&orig_ams_sess_resp) ? 1 : 0;
			cnt += hakios_swizzle_method("AMSURLResult", "object",
			    false, (IMP)hook_ams_res_object, (IMP *)&orig_ams_res_object) ? 1 : 0;
		}
	}
	if (cnt > 0 && !s_logged_ams) {
		s_logged_ams = true;
		hakios_say("AMS Store/Anisette/Keybag hooks armed (%d)", cnt);
	}
}

/* passd FinanceKit / CloudStore crash guards (strictly apple_auth/apple_passd opt-in). */
static bool
hakios_passd_financed_store(id store_type, id options)
{
	if (!g_passd_active || ![store_type isKindOfClass:[NSString class]] ||
	    ![(NSString *)store_type isEqualToString:@"NSXPCStore"] ||
	    ![options isKindOfClass:[NSDictionary class]]) {
		return false;
	}
	id service = [(NSDictionary *)options objectForKey:@"NSXPCStoreServiceName"];
	return [service isKindOfClass:[NSString class]] &&
	       [(NSString *)service hasPrefix:@"com.apple.financed."];
}

static void (*orig_passd_psc_desc)(id, SEL, id, id);
static void
hook_passd_psc_desc(id self, SEL _cmd, id desc, id completion)
{
	SEL typeSel = sel_registerName("type");
	SEL optsSel = sel_registerName("options");
	id type = [desc respondsToSelector:typeSel] ? ((id (*)(id, SEL))objc_msgSend)(desc, typeSel) : nil;
	id options = [desc respondsToSelector:optsSel] ? ((id (*)(id, SEL))objc_msgSend)(desc, optsSel) : nil;
	if (hakios_passd_financed_store(type, options)) {
		id copy = [desc copy];
		if (copy != nil) {
			SEL setType = sel_registerName("setType:");
			SEL setURL = sel_registerName("setURL:");
			SEL setOption = sel_registerName("setOption:forKey:");
			SEL setCloud = sel_registerName("setCloudKitContainerOptions:");
			if ([copy respondsToSelector:setType]) {
				((void (*)(id, SEL, id))objc_msgSend)(copy, setType, @"SQLite");
			}
			if ([copy respondsToSelector:setURL]) {
				((void (*)(id, SEL, id))objc_msgSend)(copy, setURL, [NSURL fileURLWithPath:@"/dev/null"]);
			}
			if ([copy respondsToSelector:setOption]) {
				((void (*)(id, SEL, id, id))objc_msgSend)(copy, setOption, nil, @"NSXPCStoreServiceName");
				((void (*)(id, SEL, id, id))objc_msgSend)(copy, setOption, nil, @"NSXPCStoreDaemonize");
				((void (*)(id, SEL, id, id))objc_msgSend)(copy, setOption, nil,
				    @"NSPersistentStoreRemoteChangeNotificationOptionKey");
			}
			if ([copy respondsToSelector:setCloud]) {
				((void (*)(id, SEL, id))objc_msgSend)(copy, setCloud, nil);
			}
			void (*fn)(id, SEL, id, id) = __atomic_load_n(&orig_passd_psc_desc, __ATOMIC_ACQUIRE);
			if (fn != NULL) fn(self, _cmd, copy, completion);
			return;
		}
	}
	void (*fn)(id, SEL, id, id) = __atomic_load_n(&orig_passd_psc_desc, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, desc, completion);
}

static id (*orig_passd_psc_type)(id, SEL, id, id, id, id, NSError *__autoreleasing *);
static id
hook_passd_psc_type(id self, SEL _cmd, id type, id configuration, id url, id options,
    NSError *__autoreleasing *error)
{
	id (*fn)(id, SEL, id, id, id, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_passd_psc_type, __ATOMIC_ACQUIRE);
	if (hakios_passd_financed_store(type, options)) {
		NSMutableDictionary *clean = [options mutableCopy];
		[clean removeObjectForKey:@"NSXPCStoreServiceName"];
		[clean removeObjectForKey:@"NSXPCStoreDaemonize"];
		[clean removeObjectForKey:@"NSPersistentStoreRemoteChangeNotificationOptionKey"];
		return fn != NULL ? fn(self, _cmd, @"SQLite", configuration,
		    [NSURL fileURLWithPath:@"/dev/null"], clean, error) : nil;
	}
	return fn != NULL ? fn(self, _cmd, type, configuration, url, options, error) : nil;
}

static id
hook_passd_nil0(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return nil;
}

__attribute__((ns_returns_retained)) static id
hook_passd_nil_init(__attribute__((ns_consumed)) id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return nil;
}

static void
hook_passd_noop0(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
}

static void
hook_passd_noop1(id self, SEL _cmd, id a)
{
	(void)self; (void)_cmd; (void)a;
}

static void
hook_passd_noop2(id self, SEL _cmd, id a, id b)
{
	(void)self; (void)_cmd; (void)a; (void)b;
}

static id
hook_passd_nil2(id self, SEL _cmd, id a, id b)
{
	(void)self; (void)_cmd; (void)a; (void)b;
	return nil;
}

static BOOL
hook_passd_yes_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd;
	if (error != NULL) *error = nil;
	return YES;
}

static BOOL
hook_passd_yes_arg_err(id self, SEL _cmd, id arg, NSError *__autoreleasing *error)
{
	(void)self; (void)_cmd; (void)arg;
	if (error != NULL) *error = nil;
	return YES;
}

static BOOL
hook_passd_no(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static void
hook_passd_process_messages(id self, SEL _cmd, id handler)
{
	(void)self; (void)_cmd;
	if (handler != nil) ((void (^)(void))handler)();
}

static void
install_passd_hooks(void)
{
	if (!g_passd_active) return;
	(void)hakios_swizzle_method("NSPersistentStoreCoordinator",
	    "addPersistentStoreWithDescription:completionHandler:", false,
	    (IMP)hook_passd_psc_desc, (IMP *)&orig_passd_psc_desc);
	(void)hakios_swizzle_method("NSPersistentStoreCoordinator",
	    "addPersistentStoreWithType:configuration:URL:options:error:", false,
	    (IMP)hook_passd_psc_type, (IMP *)&orig_passd_psc_type);
	(void)hakios_swizzle_method("FKPaymentTransactionProcessor", "makeTransactionProcessor", true,
	    (IMP)hook_passd_nil0, NULL);
	(void)hakios_swizzle_method("FKPaymentTransactionProcessor", "init", false,
	    (IMP)hook_passd_nil_init, NULL);

	static const char *const cloud_classes[] = {
		"PDCloudStoreContainer", "PDPassCloudStoreContainer",
		"PDPassSyncCloudStoreContainer", "PDApplePayCloudStoreContainer",
	};
	for (size_t i = 0; i < sizeof(cloud_classes) / sizeof(cloud_classes[0]); i++) {
		(void)hakios_swizzle_method(cloud_classes[i], "_queue_canInitializeContainer", false,
		    (IMP)hook_passd_no, NULL);
	}
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache", "startRefreshingMetadata", false,
	    (IMP)hook_passd_noop0, NULL);
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache", "enqueueResetRequestIfNecessary", false,
	    (IMP)hook_passd_noop0, NULL);
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache",
	    "performScheduledActivityWithIdentifier:activityCriteria:", false, (IMP)hook_passd_noop2, NULL);
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache", "updateMetadataInFinanceWithMerchantTokens:error:",
	    false, (IMP)hook_passd_yes_arg_err, NULL);
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache",
	    "deleteMetadataInFinanceForMerchantTokenWithIdentifier:error:", false, (IMP)hook_passd_yes_arg_err, NULL);
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache", "deleteAllMetadataInFinanceWithError:",
	    false, (IMP)hook_passd_yes_err, NULL);
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache", "deleteUsageMetadataInFinanceWithError:",
	    false, (IMP)hook_passd_yes_err, NULL);
	(void)hakios_swizzle_method("PDMerchantTokenMetadataCache", "scheduleUpcomingPaymentNotificationsAtDate:error:",
	    false, (IMP)hook_passd_yes_arg_err, NULL);
	(void)hakios_swizzle_method("PDPredictedTransactionNotificationCoordinator", "scheduleActivity", false,
	    (IMP)hook_passd_noop0, NULL);
	(void)hakios_swizzle_method("PDPredictedTransactionNotificationCoordinator",
	    "performScheduledActivityWithIdentifier:activityCriteria:", false, (IMP)hook_passd_noop2, NULL);
	(void)hakios_swizzle_method("FDWalletMessagingProvider", "processMessagesWithCompletionHandler:", false,
	    (IMP)hook_passd_process_messages, NULL);
	(void)hakios_swizzle_method("FDWalletMessagingProvider", "connectApplicationMessageSink:", false,
	    (IMP)hook_passd_noop1, NULL);
	(void)hakios_swizzle_method("FDWalletMessagingProvider",
	    "applicationMessageSink:createContentForMessageWithRegistration:", false, (IMP)hook_passd_nil2, NULL);
	(void)hakios_swizzle_method("FDWalletMessagingProvider",
	    "applicationMessageSink:removedMessageWithRegistration:", false, (IMP)hook_passd_noop2, NULL);
	(void)hakios_swizzle_method("FDWalletMessagingProvider",
	    "applicationMessageSink:tappedMessageWithRegistration:", false, (IMP)hook_passd_noop2, NULL);
	(void)hakios_swizzle_method("FDAccountNotificationHandler", "primaryAppleAccountWasAdded", false,
	    (IMP)hook_passd_noop0, NULL);
	(void)hakios_swizzle_method("FDAccountNotificationHandler", "primaryAppleAccountWasDeleted", false,
	    (IMP)hook_passd_noop0, NULL);
	(void)hakios_swizzle_method("PDFinanceSyncManager", "setNeedsSync", false, (IMP)hook_passd_noop0, NULL);
	(void)hakios_swizzle_method("PDFinanceSyncManager", "syncIfNeeded", false, (IMP)hook_passd_noop0, NULL);
	(void)hakios_swizzle_method("PDFinanceSyncManager", "sync", false, (IMP)hook_passd_noop0, NULL);
}

/* nehelper VPN local-authentication guard: independent, strict opt-in only. */
static BOOL (*orig_ne_should_prompt)(id, SEL);
static _Thread_local int t_in_ne_prompt = 0;

static BOOL
hook_ne_should_prompt(id self, SEL _cmd)
{
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_ne_should_prompt, __ATOMIC_ACQUIRE);
	if (t_in_ne_prompt > 0) return fn != NULL ? fn(self, _cmd) : YES;
	t_in_ne_prompt++;
	BOOL base = fn != NULL ? fn(self, _cmd) : YES;
	if (!base) {
		t_in_ne_prompt--;
		return NO;
	}
	typedef int (*mkb_lock_fn_t)(CFDictionaryRef);
	static mkb_lock_fn_t lock_fn = NULL;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		void *h = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag",
		    RTLD_LAZY | RTLD_LOCAL);
		if (h != NULL) lock_fn = (mkb_lock_fn_t)dlsym(h, "MKBGetDeviceLockState");
	});
	int lock_state = lock_fn != NULL ? lock_fn(NULL) : -1;
	BOOL skip = NO;
	if (lock_state == 3) {
		@autoreleasepool {
			Class la = objc_getClass("LAContext");
			if (la == Nil) {
				(void)dlopen("/System/Library/Frameworks/LocalAuthentication.framework/LocalAuthentication",
				    RTLD_LAZY | RTLD_GLOBAL);
				la = objc_getClass("LAContext");
			}
			if (la != Nil) {
				id ctx = [[la alloc] init];
				NSError *la_error = nil;
				BOOL can = ((BOOL (*)(id, SEL, long, NSError *__autoreleasing *))objc_msgSend)(
				    ctx, sel_registerName("canEvaluatePolicy:error:"), 2L, &la_error);
				if (!can && [la_error.domain isEqualToString:@"com.apple.LocalAuthentication"] &&
				    (la_error.code == -10 || la_error.code == -1000 || la_error.code == -5)) {
					skip = YES;
				}
				if ([ctx respondsToSelector:sel_registerName("invalidate")]) {
					((void (*)(id, SEL))objc_msgSend)(ctx, sel_registerName("invalidate"));
				}
			}
		}
	}
	t_in_ne_prompt--;
	return skip ? NO : YES;
}

static void
install_nehelper_hooks(void)
{
	if (!g_ne_vpn_on) return;
	(void)hakios_swizzle_method("NEUserNotification", "shouldPromptForLocalAuthentication", true,
	    (IMP)hook_ne_should_prompt, (IMP *)&orig_ne_should_prompt);
}

/* ============================================================================
 * Entrypoint & Lazy Image Loader Hook
 * ============================================================================ */

static pthread_mutex_t g_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_in_add_image = 0;
static volatile int g_rehook_armed = 0;
static dispatch_queue_t g_rehook_queue = NULL;

static void
hakios_install_active_hooks(void)
{
	if (g_disabled) return;
	pthread_mutex_lock(&g_hook_mu);
	if (g_is_cloudd && g_icloud_on) {
		install_cloudd_hooks();
	}
	if (g_is_cloudd && g_cloudd_persona_on) {
		install_cloudd_persona_hooks();
	}
	if (g_is_apsd && g_apns_on) {
		install_apsd_hooks();
	}
	if (g_is_icloud_auth_client && g_icloud_on) {
		install_auth_hooks();
	} else if (g_is_icloud_auth_client && g_nac_local_on) {
		install_nac_only_hooks();
	}
	if ((g_is_store_proc || g_is_preferences || g_is_accountsd) && g_icloud_on) {
		install_ams_store_hooks();
	}
	if (g_fp_active) {
		install_fp_guard_hooks();
		install_fp_ipc_hooks();
	}
	if (g_passd_active) {
		install_passd_hooks();
	}
	if (g_ne_vpn_on) {
		install_nehelper_hooks();
	}
	if (g_store_variant_b_on) {
		hakios_install_store_variant_b();
	}
	if (g_installd_fp_on) {
		hakios_install_installd_fp();
	}
	pthread_mutex_unlock(&g_hook_mu);
}

static void
hakios_image_added(const struct mach_header *hdr, intptr_t slide)
{
	(void)hdr;
	(void)slide;
	if (g_disabled || __atomic_load_n(&g_in_add_image, __ATOMIC_ACQUIRE) != 0 ||
	    __atomic_exchange_n(&g_rehook_armed, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	dispatch_async(g_rehook_queue, ^{
		__atomic_store_n(&g_rehook_armed, 0, __ATOMIC_RELEASE);
		if (!g_disabled) hakios_install_active_hooks();
	});
}

__attribute__((constructor))
static void
hakios_apple_auth_hooks_init(void)
{
	const char *pn = getprogname();
	if (pn != NULL && *pn != '\0') {
		strlcpy(g_proc, pn, sizeof(g_proc));
	}
	if (hakios_file_exists_nofollow(HAKIOS_AUTH_DISABLE_PATH)) {
		g_disabled = true;
		return;
	}

	bool master = hakios_boot_arg_one("apple_auth") ||
	              hakios_file_exists_nofollow(HAKIOS_AUTH_ENABLE_PATH);
	g_auth_master_on = master;
	g_nac_local_on = hakios_boot_arg_one("apple_nac_local");
	g_icloud_on = master || hakios_boot_arg_one("apple_icloud");
	g_cloudd_persona_on = !hakios_boot_arg_zero("apple_cloudd_persona") &&
	                      (g_icloud_on || hakios_boot_arg_one("apple_cloudd_persona"));
	g_fp_guard_on = master || hakios_boot_arg_one("apple_fp_guard");
	bool passd_on = master || hakios_boot_arg_one("apple_passd");
	g_apns_on = master || hakios_boot_arg_one("apple_apns") ||
	            hakios_file_exists_nofollow(HAKIOS_AUTH_APNS_P12_PRIMARY) ||
	            hakios_file_exists_nofollow(HAKIOS_AUTH_APNS_P12_FALLBACK);

	g_is_akd = (strcmp(g_proc, "akd") == 0);
	g_is_apsd = (strcmp(g_proc, "apsd") == 0);
	g_is_cloudd = (strcmp(g_proc, "cloudd") == 0);
	g_is_passwords = (strcmp(g_proc, "Passwords") == 0);
	g_is_preferences = (strcmp(g_proc, "Preferences") == 0);
	g_is_accountsd = (strcmp(g_proc, "accountsd") == 0);
	g_is_fp_guard_only = rw_proc_is_fp_guard_only(g_proc);
	g_is_store_proc = (strcmp(g_proc, "AppStore") == 0 ||
	                   strcmp(g_proc, "appstored") == 0 ||
	                   strcmp(g_proc, "amsaccountsd") == 0 ||
	                   strcmp(g_proc, "amsengagementd") == 0 ||
	                   strcmp(g_proc, "itunesstored") == 0 ||
	                   strcmp(g_proc, "storekitd") == 0);
	g_fp_active = g_fp_guard_on && (g_is_fp_guard_only || g_is_store_proc || g_is_preferences || g_is_accountsd);
	g_passd_active = passd_on && strcmp(g_proc, "passd") == 0;
	if (strcmp(g_proc, "nehelper") == 0) {
		struct stat ne_st;
		bool sentinel = lstat("/private/var/db/hakios-auth/ne_vpn_compat", &ne_st) == 0 &&
		    S_ISREG(ne_st.st_mode) && ne_st.st_uid == 0 && (ne_st.st_mode & 0022) == 0;
		g_ne_vpn_on = hakios_boot_arg_one("apple_ne_vpn") || sentinel;
	}
	bool variant_b = hakios_boot_arg_one("store_variant_b");
	g_store_variant_b_on = variant_b && strcmp(g_proc, "appstored") == 0;
	g_installd_fp_on = variant_b &&
	    (strcmp(g_proc, "installd") == 0 || strcmp(g_proc, "installcoordinationd") == 0);
	g_is_icloud_auth_client = g_is_akd ||
	                          g_is_accountsd ||
	                          strcmp(g_proc, "appleaccountd") == 0 ||
	                          g_is_preferences ||
	                          strcmp(g_proc, "ind") == 0 ||
	                          strcmp(g_proc, "familycircled") == 0;

	bool kc_target = g_is_icloud_auth_client || g_is_cloudd || g_is_store_proc || g_is_passwords ||
	                 strcmp(g_proc, "cdpd") == 0 ||
	                 strcmp(g_proc, "bird") == 0 ||
	                 strcmp(g_proc, "cloudphotod") == 0 ||
	                 strcmp(g_proc, "photolibraryd") == 0 ||
	                 strcmp(g_proc, "dataaccessd") == 0 ||
	                 strcmp(g_proc, "calaccessd") == 0 ||
	                 strcmp(g_proc, "com.apple.sbd") == 0 ||
	                 strcmp(g_proc, "ProtectedCloudKeySyncing") == 0 ||
	                 strcmp(g_proc, "fileproviderd") == 0 ||
	                 strcmp(g_proc, "ckdiscretionaryd") == 0 ||
	                 strcmp(g_proc, "identityservicesd") == 0;

	g_needs_kc_interpose = (g_is_apsd && g_apns_on) ||
	                       (kc_target && (g_icloud_on || hakios_boot_arg_one("apple_kc")));

	if (!g_icloud_on && !g_apns_on && !g_needs_kc_interpose && !g_cloudd_persona_on &&
	    !g_fp_active && !g_passd_active && !g_ne_vpn_on &&
	    !g_store_variant_b_on && !g_installd_fp_on && !(g_is_icloud_auth_client && g_nac_local_on)) {
		return;
	}
	hakios_say("active icloud=%d apns=%d kc=%d persona=%d", g_icloud_on ? 1 : 0,
	    g_apns_on ? 1 : 0, g_needs_kc_interpose ? 1 : 0, g_cloudd_persona_on ? 1 : 0);

	if (g_icloud_on && (g_is_preferences || g_is_accountsd || strcmp(g_proc, "amsengagementd") == 0)) {
		hakios_install_fairplayd_guard();
	}
	g_rehook_queue = dispatch_queue_create("org.unixnu.apple-auth-store.rehook", DISPATCH_QUEUE_SERIAL);
	(void)hakios_os_log_handle();
	hakios_install_active_hooks();
	if ((g_is_cloudd && (g_icloud_on || g_cloudd_persona_on)) || (g_is_apsd && g_apns_on) ||
	    ((g_is_icloud_auth_client || g_is_store_proc) && g_icloud_on) ||
	    (g_is_icloud_auth_client && g_nac_local_on) || g_fp_active || g_passd_active || g_ne_vpn_on ||
	    g_store_variant_b_on || g_installd_fp_on) {
		__atomic_store_n(&g_in_add_image, 1, __ATOMIC_RELEASE);
		_dyld_register_func_for_add_image(hakios_image_added);
		__atomic_store_n(&g_in_add_image, 0, __ATOMIC_RELEASE);
	}
}
