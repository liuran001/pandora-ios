/* SPDX-License-Identifier: MPL-2.0 */
/*
 * RedwoodAppStoreCornerFix.c -- Restores rounded squircle corners on App Store app icons.
 *
 * AppStoreKit.ArtworkView (subclass of RoundedCornerView) configures its sibling BorderView and
 * ShadowView layers with the native continuous corner radius (e.g. 9.36 / 12.48 / 16.12 pt),
 * while leaving clipImageToBounds = 0 and child UIImageView unclipped over opaque CDN icons.
 * After original layoutSubviews, this fix idempotently syncs cornerRadius / cornerCurve /
 * maskedCorners / masksToBounds onto that child UIImageView, and cleanly reverses on cell reuse.
 *
 * Kill switch: create /var/jb/.appstore_cornerfix_disabled and restart AppStore.
 * Zero PrivateFrameworks linkage; zero idle polling; zero logging.
 */
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t g_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_hooked_kit = false;
static bool g_hooked_asc = false;
static IMP g_orig_kit_layout = NULL;
static IMP g_orig_asc_layout = NULL;
static char g_synced_tag = 0;

static bool responds(id obj, const char *sel_name) {
    if (!obj || !sel_name) return false;
    return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(
               obj, sel_registerName("respondsToSelector:"), sel_registerName(sel_name)) != NO;
}

static id call_id(id obj, const char *sel_name) {
    if (!obj) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel_name));
}

static double call_double(id obj, const char *sel_name) {
    return ((double (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel_name));
}

static void call_set_double(id obj, const char *sel_name, double val) {
    ((void (*)(id, SEL, double))objc_msgSend)(obj, sel_registerName(sel_name), val);
}

static unsigned long call_ulong(id obj, const char *sel_name) {
    return ((unsigned long (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel_name));
}

static void call_set_ulong(id obj, const char *sel_name, unsigned long val) {
    ((void (*)(id, SEL, unsigned long))objc_msgSend)(obj, sel_registerName(sel_name), val);
}

static bool call_bool(id obj, const char *sel_name) {
    return ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel_name)) != NO;
}

static void call_set_bool(id obj, const char *sel_name, BOOL val) {
    ((void (*)(id, SEL, BOOL))objc_msgSend)(obj, sel_registerName(sel_name), val);
}

static void sync_artwork_view_corners(id self) {
    if (!self || !responds(self, "subviews")) return;
    id subviews = call_id(self, "subviews");
    if (!subviews || !responds(subviews, "count") || !responds(subviews, "objectAtIndex:")) return;

    unsigned long nsub = call_ulong(subviews, "count");
    if (nsub < 2) return;

    Class uiiv_cls = objc_getClass("UIImageView");
    id imgv = nil;
    id border_layer = nil;
    id shadow_layer = nil;

    for (unsigned long i = 0; i < nsub; i++) {
        id sv = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
            subviews, sel_registerName("objectAtIndex:"), i);
        if (!sv) continue;
        if (!imgv && uiiv_cls &&
            ((BOOL (*)(id, SEL, Class))objc_msgSend)(sv, sel_registerName("isKindOfClass:"), uiiv_cls)) {
            imgv = sv;
            continue;
        }
        id svl = responds(sv, "layer") ? call_id(sv, "layer") : nil;
        double sv_cr = (svl && responds(svl, "cornerRadius")) ? call_double(svl, "cornerRadius") : 0.0;
        if (sv_cr > 0.5) {
            const char *cn = class_getName(object_getClass(sv));
            if (strstr(cn, "BorderView") != NULL && !border_layer) {
                border_layer = svl;
            } else if (strstr(cn, "ShadowView") != NULL && !shadow_layer) {
                shadow_layer = svl;
            }
        }
    }

    if (!imgv) return;
    id img_layer = responds(imgv, "layer") ? call_id(imgv, "layer") : nil;
    if (!img_layer) return;

    id ref_layer = border_layer ? border_layer : shadow_layer;
    double ref_cr = (ref_layer && responds(ref_layer, "cornerRadius"))
                        ? call_double(ref_layer, "cornerRadius")
                        : 0.0;

    bool we_synced = (objc_getAssociatedObject(imgv, &g_synced_tag) != nil);
    double img_cr = responds(img_layer, "cornerRadius") ? call_double(img_layer, "cornerRadius") : 0.0;
    bool img_mtb = responds(img_layer, "masksToBounds") ? call_bool(img_layer, "masksToBounds") : false;
    bool img_clips = responds(imgv, "clipsToBounds") ? call_bool(imgv, "clipsToBounds") : false;

    if (ref_layer && ref_cr > 0.5) {
        if (!we_synced && !(img_cr < 0.5 && !img_mtb && !img_clips)) {
            return;
        }

        double diff = img_cr - ref_cr;
        if (diff < 0.0) diff = -diff;
        if (diff > 0.01 && responds(img_layer, "setCornerRadius:")) {
            call_set_double(img_layer, "setCornerRadius:", ref_cr);
        }

        id ref_curve = responds(ref_layer, "cornerCurve") ? call_id(ref_layer, "cornerCurve") : nil;
        if (ref_curve && responds(img_layer, "setCornerCurve:")) {
            id img_curve = responds(img_layer, "cornerCurve") ? call_id(img_layer, "cornerCurve") : nil;
            bool same_curve = (img_curve == ref_curve) ||
                              (img_curve != nil && responds(img_curve, "isEqualToString:") &&
                               ((BOOL (*)(id, SEL, id))objc_msgSend)(
                                   img_curve, sel_registerName("isEqualToString:"), ref_curve) != NO);
            if (!same_curve) {
                ((void (*)(id, SEL, id))objc_msgSend)(
                    img_layer, sel_registerName("setCornerCurve:"), ref_curve);
            }
        }

        unsigned long ref_mc = responds(ref_layer, "maskedCorners")
                                   ? call_ulong(ref_layer, "maskedCorners")
                                   : 0xf;
        unsigned long img_mc = responds(img_layer, "maskedCorners")
                                   ? call_ulong(img_layer, "maskedCorners")
                                   : 0;
        if (img_mc != ref_mc && responds(img_layer, "setMaskedCorners:")) {
            call_set_ulong(img_layer, "setMaskedCorners:", ref_mc);
        }

        if (!img_mtb && responds(img_layer, "setMasksToBounds:")) {
            call_set_bool(img_layer, "setMasksToBounds:", YES);
        }
        if (!img_clips && responds(imgv, "setClipsToBounds:")) {
            call_set_bool(imgv, "setClipsToBounds:", YES);
        }
        if (!we_synced) {
            objc_setAssociatedObject(imgv, &g_synced_tag, imgv, OBJC_ASSOCIATION_ASSIGN);
        }
    } else if (we_synced) {
        if (img_cr > 0.0 && responds(img_layer, "setCornerRadius:")) {
            call_set_double(img_layer, "setCornerRadius:", 0.0);
        }
        if (img_mtb && responds(img_layer, "setMasksToBounds:")) {
            call_set_bool(img_layer, "setMasksToBounds:", NO);
        }
        if (img_clips && responds(imgv, "setClipsToBounds:")) {
            call_set_bool(imgv, "setClipsToBounds:", NO);
        }
        objc_setAssociatedObject(imgv, &g_synced_tag, nil, OBJC_ASSOCIATION_ASSIGN);
    }
}

static void hook_kit_layout(id self, SEL _cmd) {
    if (g_orig_kit_layout) ((void (*)(id, SEL))g_orig_kit_layout)(self, _cmd);
    sync_artwork_view_corners(self);
}

static void hook_asc_layout(id self, SEL _cmd) {
    if (g_orig_asc_layout) ((void (*)(id, SEL))g_orig_asc_layout)(self, _cmd);
    sync_artwork_view_corners(self);
}

static bool swizzle_sel(Class cls, const char *sel_name, IMP repl, IMP *out_orig) {
    SEL sel = sel_registerName(sel_name);
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return false;
    Class sup = class_getSuperclass(cls);
    IMP sup_imp = sup ? class_getMethodImplementation(sup, sel) : NULL;
    if (class_addMethod(cls, sel, repl, method_getTypeEncoding(m))) {
        *out_orig = sup_imp ? sup_imp : method_getImplementation(m);
    } else {
        IMP prev = method_getImplementation(m);
        if (prev == repl) return true;
        *out_orig = method_setImplementation(m, repl);
    }
    return true;
}

static void try_install_hooks(void) {
    pthread_mutex_lock(&g_hook_lock);
    if (!g_hooked_kit) {
        Class c = objc_getClass("_TtC11AppStoreKit11ArtworkView");
        if (c) {
            g_hooked_kit = true;
            (void)swizzle_sel(c, "layoutSubviews", (IMP)hook_kit_layout, &g_orig_kit_layout);
        }
    }
    if (!g_hooked_asc) {
        Class c = objc_getClass("ASCArtworkView");
        if (c) {
            g_hooked_asc = true;
            (void)swizzle_sel(c, "layoutSubviews", (IMP)hook_asc_layout, &g_orig_asc_layout);
        }
    }
    pthread_mutex_unlock(&g_hook_lock);
}

static void on_image(const struct mach_header *mh, intptr_t slide) {
    (void)mh;
    (void)slide;
    try_install_hooks();
}

__attribute__((constructor))
static void redwood_appstore_corner_fix_init(void) {
    const char *p = getprogname();
    if (!p || strcmp(p, "AppStore") != 0) return;
    if (access("/var/jb/.appstore_cornerfix_disabled", F_OK) == 0) return;
    _dyld_register_func_for_add_image(on_image);
    try_install_hooks();
}
