/* SPDX-License-Identifier: MIT */
/* Shared cancelled-client XPC implementation used by production and the Darwin host test. */
#ifndef HAKIOS_APPLE_AUTH_FP_DEAD_XPC_H
#define HAKIOS_APPLE_AUTH_FP_DEAD_XPC_H

#include <dispatch/dispatch.h>
#if defined(__has_include)
#if __has_include(<xpc/xpc.h>)
#include <xpc/xpc.h>
#define HAKIOS_FP_DEAD_XPC_HAS_SDK_HEADER 1
#endif
#endif

#ifndef HAKIOS_FP_DEAD_XPC_HAS_SDK_HEADER
/* The isolated iPhoneOS16.5 SDK has no xpc/xpc.h; declare only the libSystem ABI used here. */
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef void *xpc_endpoint_t;
typedef void (^xpc_handler_t)(xpc_object_t event);
#ifndef XPC_RETURNS_RETAINED
#define XPC_RETURNS_RETAINED
#endif
extern xpc_connection_t xpc_connection_create(const char *name, dispatch_queue_t targetq);
extern xpc_endpoint_t xpc_endpoint_create(xpc_connection_t connection);
extern xpc_connection_t xpc_connection_create_from_endpoint(xpc_endpoint_t endpoint);
extern void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t targetq);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
extern void xpc_connection_cancel(xpc_connection_t connection);
extern void xpc_connection_resume(xpc_connection_t connection);
extern void xpc_release(xpc_object_t object);
#endif

#ifdef __cplusplus
extern "C" {
#endif

static inline dispatch_queue_t
rw_fp_dead_xpc_queue(void)
{
	static dispatch_queue_t s_dead_q = NULL;
	static dispatch_once_t s_once;
	dispatch_once(&s_once, ^{
		s_dead_q = dispatch_queue_create("org.unixnu.fp-dead-xpc", DISPATCH_QUEUE_SERIAL);
	});
	return s_dead_q;
}

/* Return a cancelled client, never a raw listener and never on the caller's main queue. */
static inline XPC_RETURNS_RETAINED xpc_connection_t
rw_fp_create_dead_xpc_client(void)
{
	dispatch_queue_t dead_q = rw_fp_dead_xpc_queue();
	xpc_connection_t client = NULL;
	xpc_connection_t listener = xpc_connection_create(NULL, dead_q);
	if (listener != NULL) {
		xpc_endpoint_t ep = xpc_endpoint_create(listener);
		if (ep != NULL) {
			client = xpc_connection_create_from_endpoint(ep);
			if (client != NULL) {
				if (dead_q != NULL) {
					xpc_connection_set_target_queue(client, dead_q);
				}
				xpc_connection_set_event_handler(client, ^(xpc_object_t ev) {
					(void)ev;
				});
				xpc_connection_cancel(client);
			}
#if !OS_OBJECT_USE_OBJC || !__has_feature(objc_arc)
			xpc_release(ep);
#endif
		}
		xpc_connection_set_event_handler(listener, ^(xpc_object_t ev) {
			(void)ev;
		});
		xpc_connection_cancel(listener);
		xpc_connection_resume(listener);
#if !OS_OBJECT_USE_OBJC || !__has_feature(objc_arc)
		xpc_release(listener);
#endif
	}
	return client;
}

#ifdef __cplusplus
}
#endif

#ifdef __OBJC__
#import <objc/message.h>
#import <objc/runtime.h>

/* Invalidate the anonymous pair on the private queue; preserve the client's resume balance. */
static inline void
rw_fp_finalize_dead_nsxpc(id listener, id conn)
{
	dispatch_queue_t dead_q = rw_fp_dead_xpc_queue();
	SEL s_set_q = sel_registerName("_setQueue:");
	SEL s_inv = sel_registerName("invalidate");
	SEL s_resume = sel_registerName("resume");
	if (dead_q != NULL) {
		if (listener != nil && [listener respondsToSelector:s_set_q]) {
			((void (*)(id, SEL, dispatch_queue_t))objc_msgSend)(listener, s_set_q, dead_q);
		}
		if (conn != nil && [conn respondsToSelector:s_set_q]) {
			((void (*)(id, SEL, dispatch_queue_t))objc_msgSend)(conn, s_set_q, dead_q);
		}
	}
	if (listener != nil && [listener respondsToSelector:s_inv]) {
		((void (*)(id, SEL))objc_msgSend)(listener, s_inv);
	}
	if (listener != nil && [listener respondsToSelector:s_resume]) {
		((void (*)(id, SEL))objc_msgSend)(listener, s_resume);
	}
	if (conn != nil && [conn respondsToSelector:s_inv]) {
		((void (*)(id, SEL))objc_msgSend)(conn, s_inv);
	}
}
#endif /* __OBJC__ */

#endif /* HAKIOS_APPLE_AUTH_FP_DEAD_XPC_H */
