/* fairplay_variant_compat.m -- opt-in App Store Variant B and installd FairPlay delivery.
 * Source: UniXNU/AppleAuthStore compat/AppleAuthStoreCompat.mm (63e655a..6721554), reduced to the
 * MZFinance buyProduct route named by the HakiOS integration contract. No request headers,
 * bodies, account identifiers, bundle paths, credentials, or signatures are logged or persisted.
 * Both entry points are called only for store_variant_b=1 in the matching process.
 */
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "anisetted_http.h"
#include "compat_policy.h"

#define HAKIOS_FP_APPS_ROOT "/private/var/containers/Bundle/Application"
#define HAKIOS_FP_ARMED_MARKER HAKIOS_FP_APPS_ROOT "/.rw_fpdec_armed"
#define HAKIOS_VARIANT_MAX_RESPONSE (2u * 1024u * 1024u)

static int64_t
hakios_fc_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0LL;
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void
hakios_fc_set_sock_timeout_ms(int fd, int optname, int64_t ms)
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
hakios_fc_configure_socket(int fd, int connect_ms, int io_ms)
{
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#ifdef TCP_CONNECTIONTIMEOUT
	int conn_sec = rw_loopback_connect_timeout_sec(connect_ms);
	(void)setsockopt(fd, IPPROTO_TCP, TCP_CONNECTIONTIMEOUT, &conn_sec, sizeof(conn_sec));
#endif
	hakios_fc_set_sock_timeout_ms(fd, SO_SNDTIMEO, connect_ms > 0 ? connect_ms : io_ms);
	hakios_fc_set_sock_timeout_ms(fd, SO_RCVTIMEO, io_ms);
}

static bool
hakios_fc_write_all(int fd, const void *buf, size_t len)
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

/* Bounded HTTP/1.1 transport shared by the Mescal signer and installd's loopback decrypt request. */
static NSData *
hakios_fc_loopback(uint16_t port, const char *path, const char *content_type,
    NSData *body, int timeout_ms, long *status_out)
{
	if (status_out != NULL) *status_out = 0L;
	if (path == NULL || content_type == NULL || body.length > 1024u * 1024u || timeout_ms <= 0) return nil;
	int64_t deadline_ms = hakios_fc_monotonic_ms() + (int64_t)timeout_ms;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return nil;
	hakios_fc_configure_socket(fd, timeout_ms < 1500 ? timeout_ms : 1500, timeout_ms);
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_len = sizeof(sa);
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int rc;
	do { rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa)); } while (rc < 0 && errno == EINTR);
	if (rc != 0) { close(fd); return nil; }
	NSString *head = [NSString stringWithFormat:
	    @"POST %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nContent-Type: %s\r\n"
	    @"Content-Length: %lu\r\nConnection: close\r\n\r\n",
	    path, (unsigned)port, content_type, (unsigned long)body.length];
	NSMutableData *req = [[head dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
	if (req == nil) { close(fd); return nil; }
	if (body.length > 0u) [req appendData:body];
	if (!hakios_fc_write_all(fd, req.bytes, req.length)) { close(fd); return nil; }
	NSMutableData *resp = [NSMutableData dataWithCapacity:1024u];
	uint8_t chunk[8192];
	for (;;) {
		int64_t remaining_ms = deadline_ms - hakios_fc_monotonic_ms();
		if (remaining_ms <= 0LL) { close(fd); return nil; }
		hakios_fc_set_sock_timeout_ms(fd, SO_RCVTIMEO, remaining_ms);
		ssize_t nr = read(fd, chunk, sizeof(chunk));
		if (nr < 0 && errno == EINTR) continue;
		if (nr < 0) { close(fd); return nil; }
		if (nr == 0) break;
		if (resp.length + (NSUInteger)nr > HAKIOS_VARIANT_MAX_RESPONSE) { close(fd); return nil; }
		[resp appendBytes:chunk length:(NSUInteger)nr];
	}
	close(fd);
	NSUInteger raw_len = resp.length;
	const uint8_t zero = 0;
	[resp appendBytes:&zero length:1u];
	long status = 0L;
	if (raw_len < 12u || sscanf((const char *)resp.bytes, "HTTP/%*s %ld", &status) != 1) return nil;
	if (status_out != NULL) *status_out = status;
	const uint8_t *bytes = (const uint8_t *)resp.bytes;
	for (NSUInteger i = 0u; i + 3u < raw_len; ++i) {
		if (bytes[i] == '\r' && bytes[i + 1u] == '\n' && bytes[i + 2u] == '\r' && bytes[i + 3u] == '\n') {
			NSUInteger start = i + 4u;
			return [NSData dataWithBytes:bytes + start length:raw_len - start];
		}
	}
	return nil;
}

static bool
hakios_fc_swizzle(const char *class_name, const char *selector_name, bool class_method,
    IMP replacement, IMP *original)
{
	Class cls = objc_getClass(class_name);
	SEL sel = sel_registerName(selector_name);
	if (cls == Nil || sel == NULL || replacement == NULL) return false;
	Method method = class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (method == NULL) return false;
	IMP old = method_getImplementation(method);
	/* dyld add-image callbacks repeat installation as frameworks arrive. Preserve the
	 * original IMP instead of replacing it with our own hook on the second pass. */
	if (old == replacement) return true;
	const char *types = method_getTypeEncoding(method);
	if (class_addMethod(cls, sel, replacement, types)) {
		/* The override now shadows the inherited implementation saved above. */
	} else {
		method_setImplementation(method, replacement);
	}
	if (original != NULL) *original = old;
	return true;
}

static uint64_t
hakios_variant_u64(id obj)
{
	if ([obj isKindOfClass:[NSNumber class]]) return [(NSNumber *)obj unsignedLongLongValue];
	if (![obj isKindOfClass:[NSString class]]) return 0ULL;
	const char *s = [(NSString *)obj UTF8String];
	if (s == NULL || s[0] == '\0' || s[0] == '-') return 0ULL;
	char *end = NULL;
	errno = 0;
	unsigned long long v = strtoull(s, &end, 10);
	return (errno == 0 && end != s && end != NULL && *end == '\0') ? (uint64_t)v : 0ULL;
}

static id
hakios_variant_ivar(id obj, const char *name)
{
	if (obj == nil) return nil;
	Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
	return iv != NULL ? object_getIvar(obj, iv) : nil;
}

static void
hakios_variant_set_ivar(id obj, const char *name, id value)
{
	if (obj == nil || value == nil) return;
	Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
	if (iv != NULL) object_setIvar(obj, iv, value);
}

static pthread_mutex_t g_variant_mu = PTHREAD_MUTEX_INITIALIZER;
static id g_variant_purchase = nil;
static NSURLRequest *g_variant_buy_request = nil;
static NSDictionary *g_variant_buy_body = nil;
static NSMutableDictionary<NSNumber *, NSData *> *g_variant_sinf_item = nil;
static NSMutableDictionary<NSString *, NSData *> *g_variant_sinf_bundle = nil;

static uint64_t
hakios_variant_purchase_item(id purchase)
{
	if (purchase == nil || ![purchase respondsToSelector:sel_registerName("itemID")]) return 0ULL;
	return hakios_variant_u64(((id (*)(id, SEL))objc_msgSend)(purchase, sel_registerName("itemID")));
}

static bool
hakios_variant_buy_path(NSString *path)
{
	return [path isEqualToString:@"/WebObjects/MZBuy.woa/wa/buyProduct"] ||
	       [path isEqualToString:@"/WebObjects/MZFinance.woa/wa/buyProduct"];
}

static void (*orig_variant_purchase)(id, SEL, id, id);
static void
hook_variant_purchase(id self, SEL _cmd, id purchase, id handler)
{
	pthread_mutex_lock(&g_variant_mu);
	g_variant_purchase = purchase;
	g_variant_buy_request = nil;
	g_variant_buy_body = nil;
	pthread_mutex_unlock(&g_variant_mu);
	void (*fn)(id, SEL, id, id) = __atomic_load_n(&orig_variant_purchase, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, purchase, handler);
}

static void (*orig_variant_session)(id, SEL, id, unsigned long long, id, id, id);
static void
hook_variant_session(id self, SEL _cmd, id req, unsigned long long signpost, id activity, id create_cb, id result_cb)
{
	if ([req isKindOfClass:[NSURLRequest class]]) {
		NSURLRequest *request = (NSURLRequest *)req;
		if (hakios_variant_buy_path(request.URL.path)) {
			NSDictionary *body = nil;
			if (request.HTTPBody.length > 0u) {
				id parsed = [NSPropertyListSerialization propertyListWithData:request.HTTPBody
				    options:NSPropertyListImmutable format:NULL error:nil];
				if ([parsed isKindOfClass:[NSDictionary class]]) body = (NSDictionary *)parsed;
			}
			uint64_t purchase_item = 0ULL;
			pthread_mutex_lock(&g_variant_mu);
			purchase_item = hakios_variant_purchase_item(g_variant_purchase);
			uint64_t body_item = hakios_variant_u64(body[@"salableAdamId"]);
			if (body != nil && (purchase_item == 0ULL || body_item == 0ULL || purchase_item == body_item)) {
				g_variant_buy_request = [request copy];
				g_variant_buy_body = body;
			}
			pthread_mutex_unlock(&g_variant_mu);
		}
	}
	void (*fn)(id, SEL, id, unsigned long long, id, id, id) =
	    __atomic_load_n(&orig_variant_session, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd, req, signpost, activity, create_cb, result_cb);
}

@interface HAKIOSVariantHTTPDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, strong) NSMutableData *payload;
@property(nonatomic, assign) BOOL tooLarge;
@end

@implementation HAKIOSVariantHTTPDelegate
- (instancetype)init
{
	self = [super init];
	if (self != nil) _payload = [NSMutableData dataWithCapacity:4096u];
	return self;
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
    completionHandler:(void (^)(NSURLRequest *))completionHandler
{
	(void)session; (void)task; (void)response; (void)request;
	if (completionHandler != nil) completionHandler(nil); /* never forward purchase credentials */
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)dataTask didReceiveData:(NSData *)data
{
	(void)session;
	if (self.payload.length + data.length > HAKIOS_VARIANT_MAX_RESPONSE) {
		self.tooLarge = YES;
		[dataTask cancel];
		return;
	}
	[self.payload appendData:data];
}
@end

static NSData *
hakios_variant_post(NSMutableURLRequest *req, long *status_out)
{
	if (status_out != NULL) *status_out = 0L;
	if (!rw_sync_http_allow_nsurlsession(pthread_main_np() != 0 || [NSThread isMainThread])) return nil;
	NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
	cfg.timeoutIntervalForRequest = 20.0;
	cfg.timeoutIntervalForResource = 25.0;
	cfg.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
	HAKIOSVariantHTTPDelegate *delegate = [[HAKIOSVariantHTTPDelegate alloc] init];
	NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:nil];
	__block long status = 0L;
	__block BOOL finished = NO;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSessionDataTask *task = [session dataTaskWithRequest:req completionHandler:
	    ^(NSData *data, NSURLResponse *response, NSError *error) {
		(void)data; (void)error;
		if ([response isKindOfClass:[NSHTTPURLResponse class]]) status = [(NSHTTPURLResponse *)response statusCode];
		finished = YES;
		dispatch_semaphore_signal(sem);
	}];
	[task resume];
	if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 27LL * NSEC_PER_SEC)) != 0) {
		[task cancel];
	}
	[session finishTasksAndInvalidate];
	if (!finished || delegate.tooLarge) return nil;
	if (status_out != NULL) *status_out = status;
	return delegate.payload;
}

static bool
hakios_variant_buy_host(NSString *host)
{
	if (host.length == 0u || host.length > 255u) return false;
	NSString *lower = host.lowercaseString;
	if ([lower isEqualToString:@"buy.itunes.apple.com"]) return true;
	if (![lower hasSuffix:@"-buy.itunes.apple.com"]) return false;
	NSString *prefix = [lower substringToIndex:lower.length - @"-buy.itunes.apple.com".length];
	if (prefix.length == 0u) return false;
	for (NSUInteger i = 0u; i < prefix.length; ++i) {
		unichar c = [prefix characterAtIndex:i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
	}
	return true;
}

static NSData *
hakios_variant_fetch_finance(uint64_t item_id, uint64_t evid, long *status_out)
{
	if (status_out != NULL) *status_out = 0L;
	if (pthread_main_np() != 0 || [NSThread isMainThread]) return nil;
	pthread_mutex_lock(&g_variant_mu);
	uint64_t purchase_item = hakios_variant_purchase_item(g_variant_purchase);
	NSURLRequest *captured = g_variant_buy_request;
	NSDictionary *captured_body = g_variant_buy_body;
	pthread_mutex_unlock(&g_variant_mu);
	if (item_id == 0ULL || (purchase_item != 0ULL && purchase_item != item_id) ||
	    captured == nil || captured_body == nil || !hakios_variant_buy_host(captured.URL.host)) {
		return nil;
	}
	NSString *guid = [captured_body[@"guid"] isKindOfClass:[NSString class]] ? captured_body[@"guid"] : nil;
	if (guid.length == 0u) {
		Class device = objc_getClass("AMSDevice");
		SEL guid_sel = sel_registerName("deviceGUID");
		if (device != Nil && [(id)device respondsToSelector:guid_sel]) {
			id value = ((id (*)(id, SEL))objc_msgSend)((id)device, guid_sel);
			if ([value isKindOfClass:[NSString class]]) guid = value;
		}
	}
	if (guid.length == 0u || guid.length > 128u) return nil;

	NSMutableDictionary *body = [captured_body mutableCopy];
	if (body == nil) return nil;
	body[@"salableAdamId"] = @(item_id);
	body[@"guid"] = guid;
	body[@"pricingParameters"] = @"STDRDL";
	body[@"needDiv"] = @"0";
	body[@"productType"] = @"C";
	body[@"buyWithoutAuthorization"] = @"true";
	body[@"hasAskedToFulfillPreorder"] = @"true";
	body[@"hasDoneAgeCheck"] = @"true";
	if (evid > 0ULL) {
		body[@"appExtVrsId"] = @(evid);
		[body removeObjectForKey:@"externalVersionId"];
	}
	NSError *ser_err = nil;
	NSData *xml = [NSPropertyListSerialization dataWithPropertyList:body
	    format:NSPropertyListXMLFormat_v1_0 options:0 error:&ser_err];
	if (xml.length == 0u || xml.length > 1024u * 1024u || ser_err != nil) return nil;

	NSURLComponents *parts = [NSURLComponents componentsWithString:
	    [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/buyProduct", captured.URL.host]];
	parts.queryItems = @[ [NSURLQueryItem queryItemWithName:@"guid" value:guid] ];
	NSURL *url = parts.URL;
	if (url == nil) return nil;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"POST";
	req.HTTPBody = xml;
	NSMutableDictionary *headers = [NSMutableDictionary dictionaryWithCapacity:16u];
	for (NSString *key in captured.allHTTPHeaderFields) {
		if (![key isKindOfClass:[NSString class]]) continue;
		NSString *lower = key.lowercaseString;
		if ([lower isEqualToString:@"content-length"] || [lower isEqualToString:@"host"] ||
		    [lower isEqualToString:@"x-apple-actionsignature"] || [lower hasPrefix:@"x-apple-ta-"]) continue;
		id value = captured.allHTTPHeaderFields[key];
		if ([value isKindOfClass:[NSString class]]) headers[key] = value;
	}
	headers[@"Content-Type"] = @"application/x-apple-plist";
	headers[@"User-Agent"] = @"Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6";

	uint8_t digest[CC_SHA1_DIGEST_LENGTH];
	CC_SHA1(xml.bytes, (CC_LONG)xml.length, digest);
	NSData *sig = hakios_fc_loopback(8099, "/sign", "application/octet-stream",
	    [NSData dataWithBytes:digest length:sizeof(digest)], 10000, NULL);
	if (sig.length > 0u) headers[@"X-Apple-ActionSignature"] = [sig base64EncodedStringWithOptions:0];
	for (NSString *key in headers) [req setValue:headers[key] forHTTPHeaderField:key];
	return hakios_variant_post(req, status_out);
}

static bool
hakios_variant_asset_url_allowed(NSString *url_str)
{
	if (url_str.length < 12u || url_str.length > 16384u || ![url_str hasPrefix:@"https://"]) return false;
	const char *raw = url_str.UTF8String;
	if (raw == NULL) return false;
	for (size_t i = 0u; raw[i] != '\0'; ++i) {
		unsigned char c = (unsigned char)raw[i];
		if (c < 0x20u || c == 0x7fu || c == '\\' || c == '#') return false;
	}
	NSURLComponents *parts = [NSURLComponents componentsWithString:url_str];
	NSString *host = parts.host.lowercaseString;
	if (parts.user != nil || parts.password != nil || parts.port != nil || host.length == 0u) return false;
	return [host hasSuffix:@".apple.com"] || [host hasSuffix:@".cdn-apple.com"] || [host hasSuffix:@".mzstatic.com"];
}

static bool
hakios_variant_parse_asset(NSData *response, NSString **url_out, uint64_t *size_out,
    uint64_t *uncompressed_out, NSArray<NSString *> **hashes_out, uint32_t *chunk_size_out, NSData **sinf_out)
{
	id plist = response.length > 0u ? [NSPropertyListSerialization propertyListWithData:response
	    options:NSPropertyListImmutable format:NULL error:nil] : nil;
	if (![plist isKindOfClass:[NSDictionary class]]) return false;
	NSDictionary *root = (NSDictionary *)plist;
	id failure = root[@"failureType"];
	if (([failure isKindOfClass:[NSString class]] && [(NSString *)failure length] > 0u) ||
	    ([failure respondsToSelector:@selector(integerValue)] && [failure integerValue] != 0)) return false;
	if ([root[@"status"] respondsToSelector:@selector(integerValue)] && [root[@"status"] integerValue] != 0) return false;
	NSArray *songs = [root[@"songList"] isKindOfClass:[NSArray class]] ? root[@"songList"] : nil;
	NSDictionary *item = songs.count > 0u && [songs[0] isKindOfClass:[NSDictionary class]] ? songs[0] : nil;
	NSString *url_str = [item[@"URL"] isKindOfClass:[NSString class]] ? item[@"URL"] : nil;
	id dp = item[@"dpInfo"] ?: item[@"dp-info"];
	size_t dp_len = [dp isKindOfClass:[NSData class]] ? [(NSData *)dp length] :
	    ([dp isKindOfClass:[NSString class]] ? [(NSString *)dp length] : 0u);
	if (dp_len != 0u || !hakios_variant_asset_url_allowed(url_str)) return false;

	NSDictionary *ai = [item[@"asset-info"] isKindOfClass:[NSDictionary class]] ? item[@"asset-info"] : nil;
	uint64_t file_size = hakios_variant_u64(ai[@"file-size"]);
	uint64_t uncompressed = hakios_variant_u64(ai[@"uncompressedSize"]);
	if (uncompressed == 0ULL) uncompressed = hakios_variant_u64(ai[@"uncompressed-size"]);
	if (uncompressed == 0ULL) uncompressed = hakios_variant_u64(item[@"uncompressedSize"]);
	if (uncompressed == 0ULL) uncompressed = hakios_variant_u64(item[@"uncompressed-size"]);
	NSDictionary *md = [item[@"metadata"] isKindOfClass:[NSDictionary class]] ? item[@"metadata"] : nil;
	if (uncompressed == 0ULL) uncompressed = hakios_variant_u64(md[@"uncompressedSize"]);
	if (uncompressed == 0ULL) uncompressed = hakios_variant_u64(md[@"uncompressed-size"]);

	NSArray<NSString *> *hashes = nil;
	uint32_t chunk_size = 0u;
	NSDictionary *chunks = [item[@"chunks"] isKindOfClass:[NSDictionary class]] ? item[@"chunks"] : nil;
	uint64_t cs = hakios_variant_u64(chunks[@"chunkSize"]);
	NSArray *raw_hashes = [chunks[@"hashes"] isKindOfClass:[NSArray class]] ? chunks[@"hashes"] : nil;
	bool valid_hashes = cs > 0ULL && cs <= UINT32_MAX && raw_hashes.count > 0u;
	for (id hash in raw_hashes) {
		if (![hash isKindOfClass:[NSString class]] || [(NSString *)hash length] < 32u) valid_hashes = false;
	}
	if (valid_hashes) {
		hashes = raw_hashes;
		chunk_size = (uint32_t)cs;
	}
	NSData *sinf = nil;
	NSArray *sinfs = [item[@"sinfs"] isKindOfClass:[NSArray class]] ? item[@"sinfs"] : nil;
	for (id entry in sinfs) {
		id data = [entry isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)entry)[@"sinf"] : nil;
		if ([data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0u) {
			sinf = data;
			break;
		}
	}
	if (url_out != NULL) *url_out = url_str;
	if (size_out != NULL) *size_out = file_size;
	if (uncompressed_out != NULL) *uncompressed_out = uncompressed;
	if (hashes_out != NULL) *hashes_out = hashes;
	if (chunk_size_out != NULL) *chunk_size_out = chunk_size;
	if (sinf_out != NULL) *sinf_out = sinf;
	return true;
}

static void
hakios_variant_sinf_store(uint64_t item_id, NSString *bundle_id, NSData *sinf)
{
	if (sinf.length < 64u || sinf.length > 65536u) return;
	pthread_mutex_lock(&g_variant_mu);
	if (item_id > 0ULL) {
		if (g_variant_sinf_item == nil) g_variant_sinf_item = [NSMutableDictionary dictionaryWithCapacity:8u];
		if (g_variant_sinf_item.count >= 32u && g_variant_sinf_item[@(item_id)] == nil) {
			[g_variant_sinf_item removeObjectForKey:g_variant_sinf_item.allKeys.firstObject];
		}
		g_variant_sinf_item[@(item_id)] = sinf;
	}
	if (bundle_id.length > 0u && bundle_id.length <= 256u) {
		if (g_variant_sinf_bundle == nil) g_variant_sinf_bundle = [NSMutableDictionary dictionaryWithCapacity:8u];
		if (g_variant_sinf_bundle.count >= 32u && g_variant_sinf_bundle[bundle_id] == nil) {
			[g_variant_sinf_bundle removeObjectForKey:g_variant_sinf_bundle.allKeys.firstObject];
		}
		g_variant_sinf_bundle[bundle_id] = sinf;
	}
	pthread_mutex_unlock(&g_variant_mu);
}

static NSData *
hakios_variant_sinf_load(uint64_t item_id, NSString *bundle_id)
{
	pthread_mutex_lock(&g_variant_mu);
	NSData *sinf = item_id > 0ULL ? g_variant_sinf_item[@(item_id)] : nil;
	if (sinf == nil && bundle_id.length > 0u) sinf = g_variant_sinf_bundle[bundle_id];
	pthread_mutex_unlock(&g_variant_mu);
	return sinf;
}

static void (*orig_variant_download)(id, SEL, id);
static void
hook_variant_download(id self, SEL _cmd, id handler)
{
	void (*fn)(id, SEL, id) = __atomic_load_n(&orig_variant_download, __ATOMIC_ACQUIRE);
	id pkg = hakios_variant_ivar(self, "_package");
	id install = hakios_variant_ivar(self, "_install");
	id props_obj = hakios_variant_ivar(pkg, "_propertyValues");
	id install_props = hakios_variant_ivar(install, "_propertyValues");
	if ([props_obj isKindOfClass:[NSDictionary class]] && [install_props isKindOfClass:[NSDictionary class]]) {
		NSDictionary *props = (NSDictionary *)props_obj;
		NSDictionary *ip = (NSDictionary *)install_props;
		id dp = props[@"dp_info"];
		size_t dp_len = [dp isKindOfClass:[NSData class]] ? [(NSData *)dp length] : 0u;
		uint64_t item_id = hakios_variant_u64(ip[@"item_id"]);
		if (item_id == 0ULL) item_id = hakios_variant_u64(ip[@"adam_id"]);
		uint64_t evid = hakios_variant_u64(ip[@"evid"]);
		if (evid == 0ULL) evid = hakios_variant_u64(props[@"evid"]);
		if (evid == 0ULL) evid = hakios_variant_u64(ip[@"store_software_version_id"]);
		if (evid == 0ULL) evid = hakios_variant_u64(ip[@"external_version_id"]);
		if (dp_len > 0u && item_id > 0ULL) {
			long status = 0L;
			NSData *response = hakios_variant_fetch_finance(item_id, evid, &status);
			NSString *asset_url = nil;
			uint64_t file_size = 0ULL, uncompressed = 0ULL;
			NSArray<NSString *> *hashes = nil;
			uint32_t chunk_size = 0u;
			NSData *sinf = nil;
			if (status == 200L && hakios_variant_parse_asset(response, &asset_url, &file_size,
			    &uncompressed, &hashes, &chunk_size, &sinf)) {
				NSURL *new_url = [NSURL URLWithString:asset_url];
				NSMutableDictionary *mut = [props mutableCopy];
				if (new_url != nil && mut != nil) {
					uint64_t old_disk = hakios_variant_u64(mut[@"disk_usage"]);
					uint64_t half = file_size / 2ULL;
					uint64_t estimate = file_size <= UINT64_MAX - half ? file_size + half : UINT64_MAX;
					uint64_t new_disk = uncompressed > estimate ? uncompressed : estimate;
					if (old_disk > new_disk) new_disk = old_disk;
					mut[@"package_url"] = new_url;
					[mut removeObjectsForKeys:@[ @"dp_info", @"clear_hash_array", @"data_promise_id",
					    @"variant_id", @"bytes_offset", @"bytes_remaining", @"delta_algorithm" ]];
					mut[@"compression"] = @0;
					mut[@"streaming_zip"] = @0;
					if (file_size > 0ULL) mut[@"bytes_total"] = @(file_size);
					else [mut removeObjectForKey:@"bytes_total"];
					if (new_disk > 0ULL) mut[@"disk_usage"] = @(new_disk);
					if (hashes.count > 0u && chunk_size > 0u) {
						mut[@"hash_array"] = hashes;
						mut[@"hash_size"] = @(chunk_size);
						mut[@"hash_type"] = @1;
					} else {
						[mut removeObjectsForKeys:@[ @"hash_array", @"hash_size", @"hash_type" ]];
					}
					if (sinf.length > 0u) {
						mut[@"sinf"] = sinf;
						NSString *bundle_id = [ip[@"bundle_id"] isKindOfClass:[NSString class]] ? ip[@"bundle_id"] : nil;
						hakios_variant_sinf_store(item_id, bundle_id, sinf);
					}
					hakios_variant_set_ivar(pkg, "_propertyValues", mut);
				}
			}
		}
	}
	if (fn != NULL) fn(self, _cmd, handler);
}

static void (*orig_variant_install_main)(id, SEL);
static void
hook_variant_install_main(id self, SEL _cmd)
{
	id pkg = hakios_variant_ivar(self, "_package");
	id install = hakios_variant_ivar(self, "_install");
	id props_obj = hakios_variant_ivar(pkg, "_propertyValues");
	id install_props = hakios_variant_ivar(install, "_propertyValues");
	if ([props_obj isKindOfClass:[NSDictionary class]] && [install_props isKindOfClass:[NSDictionary class]]) {
		NSDictionary *props = (NSDictionary *)props_obj;
		NSDictionary *ip = (NSDictionary *)install_props;
		uint64_t item_id = hakios_variant_u64(ip[@"item_id"]);
		if (item_id == 0ULL) item_id = hakios_variant_u64(ip[@"adam_id"]);
		NSString *bundle_id = [ip[@"bundle_id"] isKindOfClass:[NSString class]] ? ip[@"bundle_id"] : nil;
		NSData *sinf = hakios_variant_sinf_load(item_id, bundle_id);
		if (sinf.length >= 64u && sinf.length <= 65536u && ![props[@"sinf"] isEqual:sinf]) {
			NSMutableDictionary *mut = [props mutableCopy];
			if (mut != nil) {
				mut[@"sinf"] = sinf;
				[mut removeObjectForKey:@"dp_info"];
				hakios_variant_set_ivar(pkg, "_propertyValues", mut);
			}
		}
	}
	void (*fn)(id, SEL) = __atomic_load_n(&orig_variant_install_main, __ATOMIC_ACQUIRE);
	if (fn != NULL) fn(self, _cmd);
}

void
hakios_install_store_variant_b(void)
{
	(void)hakios_fc_swizzle("ASDPurchaseManager", "startPurchase:withResultHandler:", false,
	    (IMP)hook_variant_purchase, (IMP *)&orig_variant_purchase);
	(void)hakios_fc_swizzle("AMSURLSession",
	    "createDataTaskWithRequest:signpostID:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:",
	    false, (IMP)hook_variant_session, (IMP *)&orig_variant_session);
	(void)hakios_fc_swizzle("AppInstallDownloadTask", "mainWithCompletionHandler:", false,
	    (IMP)hook_variant_download, (IMP *)&orig_variant_download);
	(void)hakios_fc_swizzle("AppInstallInstallTask", "main", false,
	    (IMP)hook_variant_install_main, (IMP *)&orig_variant_install_main);
}

/* installd: resolve the live .app, request synchronous decryption, then retain stock installation. */
static BOOL (*orig_mi_validate_sinf)(id, SEL, id *);
static BOOL (*orig_mi_finalize)(id, SEL, id *);
static uint32_t g_mi_req_seq = 0u;

static bool
hakios_mi_responds(id obj, const char *name)
{
	return obj != nil && [obj respondsToSelector:sel_registerName(name)];
}

static id
hakios_mi_get(id obj, const char *name)
{
	return hakios_mi_responds(obj, name) ? ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName(name)) : nil;
}

static const char *
hakios_mi_url_path(id url)
{
	if (url == nil) return NULL;
	if (hakios_mi_responds(url, "fileSystemRepresentation")) {
		return ((const char *(*)(id, SEL))objc_msgSend)(url, sel_registerName("fileSystemRepresentation"));
	}
	id path = hakios_mi_get(url, "path");
	return [path isKindOfClass:[NSString class]] ? [(NSString *)path UTF8String] : NULL;
}

static bool
hakios_mi_find_app(const char *container, char *out, size_t cap)
{
	if (container == NULL || container[0] != '/') return false;
	int dfd = open(container, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dfd < 0) return false;
	DIR *dir = fdopendir(dfd);
	if (dir == NULL) { close(dfd); return false; }
	bool found = false;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		size_t len = strlen(de->d_name);
		if (de->d_name[0] == '.' || len < 5u || strcasecmp(de->d_name + len - 4u, ".app") != 0) continue;
		char candidate[1024];
		int n = snprintf(candidate, sizeof(candidate), "%s/%s", container, de->d_name);
		if (n > 0 && (size_t)n < sizeof(candidate) &&
		    rw_fpdec_normalize_bundle_path(HAKIOS_FP_APPS_ROOT, candidate, out, cap)) {
			found = true;
			break;
		}
	}
	closedir(dir);
	return found;
}

static bool
hakios_mi_bundle_path(id installable, char *out, size_t cap)
{
	id bc = hakios_mi_get(installable, "bundleContainer");
	for (int pass = 0; pass < 2; ++pass) {
		id bundle = hakios_mi_get(pass == 0 ? bc : installable, "bundle");
		id url = hakios_mi_get(bundle, "bundleURL");
		const char *path = hakios_mi_url_path(url);
		if (path != NULL && rw_fpdec_normalize_bundle_path(HAKIOS_FP_APPS_ROOT, path, out, cap)) return true;
	}
	const char *container = hakios_mi_url_path(hakios_mi_get(bc, "containerURL"));
	if (hakios_mi_find_app(container, out, cap)) return true;
	id journal = hakios_mi_get(installable, "journalEntry");
	id jbc = hakios_mi_get(journal, "bundleContainer");
	container = hakios_mi_url_path(hakios_mi_get(jbc, "containerURL"));
	return hakios_mi_find_app(container, out, cap);
}

static bool
hakios_mi_http_decrypt(const char *bundle)
{
	NSData *body = [NSData dataWithBytes:bundle length:strlen(bundle)];
	long status = 0L;
	(void)hakios_fc_loopback(6969, "/v1/fairplay/decrypt", "text/plain", body, 45000, &status);
	return status == 200L;
}

static void
hakios_mi_sync_decrypt(const char *bundle)
{
	if (hakios_mi_http_decrypt(bundle)) return;
	uint32_t seq = __atomic_fetch_add(&g_mi_req_seq, 1u, __ATOMIC_RELAXED) + 1u;
	char tmp[256], req[256];
	int tn = snprintf(tmp, sizeof(tmp), "%s/.rw_fpdec_tmp_%d_%u", HAKIOS_FP_APPS_ROOT, getpid(), seq);
	int rn = snprintf(req, sizeof(req), "%s/.rw_fpdec_req_%d_%u", HAKIOS_FP_APPS_ROOT, getpid(), seq);
	if (tn <= 0 || (size_t)tn >= sizeof(tmp) || rn <= 0 || (size_t)rn >= sizeof(req)) return;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd < 0) return;
	size_t len = strlen(bundle);
	bool ok = hakios_fc_write_all(fd, bundle, len) && hakios_fc_write_all(fd, "\n", 1u);
	if (close(fd) != 0) ok = false;
	if (!ok || rename(tmp, req) != 0) { unlink(tmp); return; }
	for (unsigned i = 0u; i < 900u && access(req, F_OK) == 0; ++i) usleep(50000u);
	(void)unlink(req);
}

static BOOL
hook_mi_validate_sinf(id self, SEL _cmd, id *error_out)
{
	BOOL (*fn)(id, SEL, id *) = __atomic_load_n(&orig_mi_validate_sinf, __ATOMIC_ACQUIRE);
	if (fn == NULL) return YES;
	id local_error = nil;
	BOOL ok = fn(self, _cmd, &local_error);
	if (ok == NO && [local_error isKindOfClass:[NSError class]]) {
		NSError *error = (NSError *)local_error;
		if ([error.domain isEqualToString:@"MIInstallerErrorDomain"] && (error.code == 120 || error.code == 174)) {
			if (error_out != NULL) *error_out = nil;
			return YES;
		}
	}
	if (error_out != NULL) *error_out = local_error;
	return ok;
}

static BOOL
hook_mi_finalize(id self, SEL _cmd, id *error_out)
{
	BOOL (*fn)(id, SEL, id *) = __atomic_load_n(&orig_mi_finalize, __ATOMIC_ACQUIRE);
	if (fn == NULL) return NO;
	BOOL ok = fn(self, _cmd, error_out);
	if (ok == NO || self == nil || access(HAKIOS_FP_ARMED_MARKER, F_OK) != 0) return ok;
	if (hakios_mi_responds(self, "isPlaceholderInstall") &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isPlaceholderInstall"))) return YES;
	char bundle[1024];
	if (!hakios_mi_bundle_path(self, bundle, sizeof(bundle))) return YES;
	char sc_dir[1056];
	int n = snprintf(sc_dir, sizeof(sc_dir), "%s/SC_Info", bundle);
	struct stat st;
	if (n <= 0 || (size_t)n >= sizeof(sc_dir) || stat(sc_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return YES;
	hakios_mi_sync_decrypt(bundle);
	return YES;
}

void
hakios_install_installd_fp(void)
{
	(void)hakios_fc_swizzle("MIExecutableBundle", "validateSinfWithError:", false,
	    (IMP)hook_mi_validate_sinf, (IMP *)&orig_mi_validate_sinf);
	(void)hakios_fc_swizzle("MIInstallableBundle", "finalizeInstallationWithError:", false,
	    (IMP)hook_mi_finalize, (IMP *)&orig_mi_finalize);
}
