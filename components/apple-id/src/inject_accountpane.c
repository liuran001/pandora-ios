/*
 * libhakios-accountpane.dylib -- injected into Preferences (etc/inject.conf).
 *
 * (popsicle 2026-11-30) The baked, unverifiable iCloud account makes Settings show an "Update Apple
 * Account Settings" repair cell (a CFU) under the Apple Account / iCloud pane. It is a PSSpecifier added
 * by AccountSettingsUI's ACUISettingsController. Hook -[PSListController specifiers], and for the account
 * controllers drop the CFU/repair specifier by name, so the cell disappears. Logs every account-ish cell
 * it sees (Preferences' stderr/console IS captured) so the exact title/identifier is visible to refine.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>

static void
say(const char *fmt, ...)
{
	static int fd = -2;
	char buf[1024];
	va_list ap;
	int n;

	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_APPEND);
	}
	if (fd < 0) {
		return;
	}
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
	}
}

static id msg(id o, const char *sel) { return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)); }

/* should this specifier be dropped? (the account-repair CFU cell) */
static int
is_cfu_cell(id spec)
{
	id name = msg(spec, "name");
	const char *n;

	if (name == NULL) {
		return 0;
	}
	n = ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String"));
	if (n == NULL) {
		return 0;
	}
	/* the repair/CFU titles iOS uses; the legit account cell is just "Apple Account" and is kept */
	if (strstr(n, "Update Apple Account") != NULL || strstr(n, "Update Apple ID") != NULL ||
	    strstr(n, "Verification") != NULL || (strstr(n, "Sign In") != NULL && strstr(n, "iCloud") != NULL) ||
	    strstr(n, "Account Settings Updated") != NULL) {
		return 1;
	}
	return 0;
}

/* Local UI only: no request or server-bound header is changed here. */
static id
nsstr(const char *utf8)
{
	return ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"),
	    sel_registerName("stringWithUTF8String:"), utf8);
}

static const char *
utf8_of(id s)
{
	if (s == NULL) {
		return NULL;
	}
	return ((const char *(*)(id, SEL))objc_msgSend)(s, sel_registerName("UTF8String"));
}

static id
rewrite_this_mac_label(id s)
{
	const char *u;

	if (s == NULL || CFStringGetLength((CFStringRef)s) > 48) {
		return NULL;
	}
	u = utf8_of(s);
	if (u == NULL) {
		return NULL;
	}
	if (strstr(u, "\xe6\xad\xa4 MacBook") != NULL || strstr(u, "\xe6\xad\xa4MacBook") != NULL) {
		return nsstr("\xe6\xad\xa4 iPhone");
	}
	if (strstr(u, "This MacBook") != NULL) {
		return nsstr("This iPhone");
	}
	return NULL;
}

static char kThisIphoneCellKey;

static id
iphone_symbol_image(void)
{
	Class uiImg = objc_getClass("UIImage");
	Class symCfg = objc_getClass("UIImageSymbolConfiguration");
	id img = NULL;

	if (uiImg == NULL) {
		return NULL;
	}
	if (symCfg != NULL) {
		id cfg = ((id (*)(id, SEL, double, long))objc_msgSend)((id)symCfg,
		    sel_registerName("configurationWithPointSize:weight:"), 24.0, 4L);
		if (cfg != NULL) {
			img = ((id (*)(id, SEL, id, id))objc_msgSend)((id)uiImg,
			    sel_registerName("systemImageNamed:withConfiguration:"), nsstr("iphone"), cfg);
		}
	}
	if (img == NULL) {
		img = ((id (*)(id, SEL, id))objc_msgSend)((id)uiImg, sel_registerName("systemImageNamed:"), nsstr("iphone"));
	}
	if (img != NULL) {
		img = ((id (*)(id, SEL, long))objc_msgSend)(img, sel_registerName("imageWithRenderingMode:"), 2L);
	}
	return img;
}

static id
label_tint_color(void)
{
	Class uiColor = objc_getClass("UIColor");
	return uiColor != NULL
	    ? ((id (*)(id, SEL))objc_msgSend)((id)uiColor, sel_registerName("labelColor")) : NULL;
}

static id
find_enclosing_cell(id view)
{
	Class tblCell = objc_getClass("UITableViewCell");
	Class colCell = objc_getClass("UICollectionViewCell");
	id cur = view;

	for (int depth = 0; cur != NULL && depth < 10; depth++) {
		if ((tblCell != NULL && ((BOOL (*)(id, SEL, Class))objc_msgSend)(cur, sel_registerName("isKindOfClass:"), tblCell)) ||
		    (colCell != NULL && ((BOOL (*)(id, SEL, Class))objc_msgSend)(cur, sel_registerName("isKindOfClass:"), colCell))) {
			return cur;
		}
		cur = msg(cur, "superview");
	}
	return NULL;
}

static int
is_view_inside_content_view(id view, id cell)
{
	id cv = msg(cell, "contentView");
	id cur = view;

	if (cv == NULL) {
		return 1;
	}
	for (int depth = 0; cur != NULL && depth < 10; depth++) {
		if (cur == cv) {
			return 1;
		}
		if (cur == cell) {
			return 0;
		}
		cur = msg(cur, "superview");
	}
	return 0;
}

static void (*old_imageview_set_image)(id, SEL, id);

static void
apply_iphone_icon_in_subtree(id root, id cell, int depth)
{
	Class imgViewCls;
	id subs;
	unsigned long n, i;

	if (root == NULL || depth > 6) {
		return;
	}
	imgViewCls = objc_getClass("UIImageView");
	if (imgViewCls != NULL && ((BOOL (*)(id, SEL, Class))objc_msgSend)(root, sel_registerName("isKindOfClass:"), imgViewCls)) {
		if (is_view_inside_content_view(root, cell)) {
			id icon = iphone_symbol_image();
			if (icon != NULL) {
				id tint = label_tint_color();
				if (tint != NULL) {
					((void (*)(id, SEL, id))objc_msgSend)(root, sel_registerName("setTintColor:"), tint);
				}
				((void (*)(id, SEL, long))objc_msgSend)(root, sel_registerName("setContentMode:"), 1L);
				if (old_imageview_set_image != NULL) {
					old_imageview_set_image(root, sel_registerName("setImage:"), icon);
				} else {
					((void (*)(id, SEL, id))objc_msgSend)(root, sel_registerName("setImage:"), icon);
				}
			}
		}
		return;
	}
	subs = msg(root, "subviews");
	if (subs == NULL) {
		return;
	}
	n = ((unsigned long (*)(id, SEL))objc_msgSend)(subs, sel_registerName("count"));
	for (i = 0; i < n; i++) {
		id sub = ((id (*)(id, SEL, unsigned long))objc_msgSend)(subs, sel_registerName("objectAtIndex:"), i);
		apply_iphone_icon_in_subtree(sub, cell, depth + 1);
	}
}

static void
mark_and_patch_cell_from_label(id label)
{
	id cell = find_enclosing_cell(label);
	id cv;

	if (cell == NULL) {
		return;
	}
	objc_setAssociatedObject(cell, &kThisIphoneCellKey, nsstr("1"), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	cv = msg(cell, "contentView");
	apply_iphone_icon_in_subtree(cv != NULL ? cv : cell, cell, 0);
}

static void
new_imageview_set_image(id self, SEL _cmd, id image)
{
	if (image != NULL && self != NULL) {
		id cell = find_enclosing_cell(self);
		if (cell != NULL && objc_getAssociatedObject(cell, &kThisIphoneCellKey) != NULL &&
		    is_view_inside_content_view(self, cell)) {
			id icon = iphone_symbol_image();
			if (icon != NULL) {
				id tint = label_tint_color();
				if (tint != NULL) {
					((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("setTintColor:"), tint);
				}
				((void (*)(id, SEL, long))objc_msgSend)(self, sel_registerName("setContentMode:"), 1L);
				image = icon;
			}
		}
	}
	old_imageview_set_image(self, _cmd, image);
}

static void
patch_this_device_specifier(id spec)
{
	id keys[2] = { nsstr("cellSubtitleText"), nsstr("value") };
	int matched = 0;

	for (int k = 0; k < 2; k++) {
		id val = ((id (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("propertyForKey:"), keys[k]);
		if (val != NULL && ((BOOL (*)(id, SEL, Class))objc_msgSend)(val, sel_registerName("isKindOfClass:"), objc_getClass("NSString"))) {
			id rep = rewrite_this_mac_label(val);
			if (rep != NULL) {
				((void (*)(id, SEL, id, id))objc_msgSend)(spec, sel_registerName("setProperty:forKey:"), rep, keys[k]);
				matched = 1;
			}
		}
	}
	if (matched) {
		id icon = iphone_symbol_image();
		if (icon != NULL) {
			((void (*)(id, SEL, id, id))objc_msgSend)(spec, sel_registerName("setProperty:forKey:"), icon, nsstr("iconImage"));
			((void (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("removePropertyForKey:"), nsstr("lazy-iconURL"));
		}
	}
}

static void (*old_label_set_text)(id, SEL, id);
static void
new_label_set_text(id self, SEL _cmd, id text)
{
	int matched = 0;

	if (text != NULL) {
		id rep = rewrite_this_mac_label(text);
		if (rep != NULL) {
			text = rep;
			matched = 1;
		}
	}
	old_label_set_text(self, _cmd, text);
	if (matched && self != NULL) {
		mark_and_patch_cell_from_label(self);
		CFRetain((CFTypeRef)self);
		dispatch_async(dispatch_get_main_queue(), ^{
			mark_and_patch_cell_from_label(self);
			CFRelease((CFTypeRef)self);
		});
	}
}

static id (*old_specifiers)(id, SEL);
static id
new_specifiers(id self, SEL _cmd)
{
	id specs = old_specifiers(self, _cmd);
	const char *cls = object_getClassName(self);
	int touch = cls != NULL && (strstr(cls, "ACUISettings") != NULL || strstr(cls, "AppleAccount") != NULL ||
	    strstr(cls, "iCloud") != NULL || strstr(cls, "AAUI") != NULL || strstr(cls, "AccountsUI") != NULL);
	unsigned long n, i;
	id kept;
	int removed = 0;

	if (specs == NULL || !touch) {
		return specs;
	}
	n = ((unsigned long (*)(id, SEL))objc_msgSend)(specs, sel_registerName("count"));
	kept = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSMutableArray"), sel_registerName("array"));
	for (i = 0; i < n; i++) {
		id spec = ((id (*)(id, SEL, unsigned long))objc_msgSend)(specs, sel_registerName("objectAtIndex:"), i);
		id name = msg(spec, "name");
		const char *nm = name != NULL ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : "(nil)";

		if (is_cfu_cell(spec)) {
			say("hakios: accountpane: %s: DROPPED cell \"%s\"\n", cls, nm != NULL ? nm : "");
			removed++;
			continue;
		}
		patch_this_device_specifier(spec);
		if (nm != NULL && (strstr(nm, "Account") != NULL || strstr(nm, "Apple") != NULL || strstr(nm, "iCloud") != NULL || strstr(nm, "Update") != NULL)) {
			say("hakios: accountpane: %s: cell \"%s\" (kept)\n", cls, nm);
		}
		((void (*)(id, SEL, id))objc_msgSend)(kept, sel_registerName("addObject:"), spec);
	}
	if (removed > 0) {
		return kept;
	}
	return specs;
}

__attribute__((constructor))
static void
hakios_accountpane_init(void)
{
	Class pslc;
	Method m;

	pslc = objc_getClass("PSListController");
	if (pslc != NULL) {
		m = class_getInstanceMethod(pslc, sel_registerName("specifiers"));
		if (m != NULL) {
			old_specifiers = (id (*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_specifiers);
			say("hakios: accountpane: hooked -[PSListController specifiers]\n");
		}
	}

	Class uilabel = objc_getClass("UILabel");
	if (uilabel != NULL) {
		m = class_getInstanceMethod(uilabel, sel_registerName("setText:"));
		if (m != NULL) {
			old_label_set_text = (void (*)(id, SEL, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_label_set_text);
		}
	}
	Class uiimgview = objc_getClass("UIImageView");
	if (uiimgview != NULL) {
		m = class_getInstanceMethod(uiimgview, sel_registerName("setImage:"));
		if (m != NULL) {
			old_imageview_set_image = (void (*)(id, SEL, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_imageview_set_image);
		}
	}
}
