/*
 * The pictures and colours that are in Apple's asset catalogues for a P3 display alone (2026-12-22, pandora; linked into
 * libhakios-statusbar.dylib, which every application gets, and into SpringBoard's library).
 *
 * The loader tells Darwin that the screen is sRGB (arch/arm64/boot/src/devicetree.c, "artwork-display-gamut"): with P3 the window
 * server and WebKit take surfaces of ten bits a colour, which the display's driver does not show. But the firmware is thinned for
 * a phone whose display is P3, and thousands of its pictures are there in that variant only (tiann/iDroid counted 4,352 in 138
 * catalogues of iOS 27.2.1, change 184e10e; Journal ends as it opens, on one of them). CoreUI looks for the variant it is asked
 * for and answers nil: a picture missing, or an application's end.
 *
 * So here: what is not found for sRGB is looked for once more for P3, and nothing else changes. CoreAnimation converts the
 * colours when it draws. HAKIOS_P3_PICTURES_OFF=1 in the environment: not done.
 */
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GAMUT_SRGB      0
#define GAMUT_P3        1

static atomic_uint found;

static id
from_p3(id picture)
{
	if (picture != nil && atomic_fetch_add(&found, 1) == 0) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

		if (fd >= 0) {
			dprintf(fd, "hakios: p3 pictures: %s[%d]: a first one that the catalogue has for P3 alone\n", getprogname(), getpid());
			close(fd);
		}
	}
	return picture;
}

typedef long q;
typedef unsigned long Q;

static id (*was_lookup)(id, SEL, id, double, q, Q, q, q, q, q, id, id);
static id
now_lookup(id self, SEL sel, id name, double scale, q idiom, Q subtype, q gamut, q direction, q across, q down, id appearance, id locale)
{
	id picture = was_lookup(self, sel, name, scale, idiom, subtype, gamut, direction, across, down, appearance, locale);

	return picture != nil || gamut != GAMUT_SRGB ? picture :
	    from_p3(was_lookup(self, sel, name, scale, idiom, subtype, GAMUT_P3, direction, across, down, appearance, locale));
}

static id (*was_image)(id, SEL, id, double, q, Q, q, q, q, q, id, id);
static id
now_image(id self, SEL sel, id name, double scale, q idiom, Q subtype, q gamut, q direction, q across, q down, id appearance, id locale)
{
	id picture = was_image(self, sel, name, scale, idiom, subtype, gamut, direction, across, down, appearance, locale);

	return picture != nil || gamut != GAMUT_SRGB ? picture :
	    from_p3(was_image(self, sel, name, scale, idiom, subtype, GAMUT_P3, direction, across, down, appearance, locale));
}

static id (*was_vector)(id, SEL, id, double, q, Q, q, q, q, q, q, id);
static id
now_vector(id self, SEL sel, id name, double scale, q idiom, Q subtype, q gamut, q direction, q across, q down, q appearance, id locale)
{
	id picture = was_vector(self, sel, name, scale, idiom, subtype, gamut, direction, across, down, appearance, locale);

	return picture != nil || gamut != GAMUT_SRGB ? picture :
	    from_p3(was_vector(self, sel, name, scale, idiom, subtype, GAMUT_P3, direction, across, down, appearance, locale));
}

static id (*was_stack)(id, SEL, id, double, q, Q, Q, id, id);
static id
now_stack(id self, SEL sel, id name, double scale, q idiom, Q subtype, Q gamut, id appearance, id locale)
{
	id picture = was_stack(self, sel, name, scale, idiom, subtype, gamut, appearance, locale);

	return picture != nil || gamut != GAMUT_SRGB ? picture :
	    from_p3(was_stack(self, sel, name, scale, idiom, subtype, GAMUT_P3, appearance, locale));
}

static id (*was_colour)(id, SEL, id, q, q, id);
static id
now_colour(id self, SEL sel, id name, q gamut, q idiom, id appearance)
{
	id colour = was_colour(self, sel, name, gamut, idiom, appearance);

	return colour != nil || gamut != GAMUT_SRGB ? colour : from_p3(was_colour(self, sel, name, GAMUT_P3, idiom, appearance));
}

static id (*was_gradient)(id, SEL, id, q, q, id);
static id
now_gradient(id self, SEL sel, id name, q gamut, q idiom, id appearance)
{
	id gradient = was_gradient(self, sel, name, gamut, idiom, appearance);

	return gradient != nil || gamut != GAMUT_SRGB ? gradient : from_p3(was_gradient(self, sel, name, GAMUT_P3, idiom, appearance));
}

__attribute__((constructor))
static void
p3_pictures_init(void)
{
	/* (a method whose types are not these is of another CoreUI: left alone) */
	const struct {
		const char *name, *types;
		void *now, *was;
	} methods[] = {
		{ "_namedLookupWithName:scaleFactor:deviceIdiom:deviceSubtype:displayGamut:layoutDirection:sizeClassHorizontal:"
		    "sizeClassVertical:appearanceName:locale:", "@96@0:8@16d24q32Q40q48q56q64q72@80@88", (void *)now_lookup, &was_lookup },
		{ "imageWithName:scaleFactor:deviceIdiom:deviceSubtype:displayGamut:layoutDirection:sizeClassHorizontal:"
		    "sizeClassVertical:appearanceName:locale:", "@96@0:8@16d24q32Q40q48q56q64q72@80@88", (void *)now_image, &was_image },
		{ "_namedVectorImageWithName:scaleFactor:deviceIdiom:deviceSubtype:displayGamut:layoutDirection:sizeClassHorizontal:"
		    "sizeClassVertical:appearanceIdentifier:locale:", "@96@0:8@16d24q32Q40q48q56q64q72q80@88", (void *)now_vector, &was_vector },
		{ "iconLayerStackWithName:scaleFactor:deviceIdiom:deviceSubtype:displayGamut:appearanceName:locale:",
		    "@72@0:8@16d24q32Q40Q48@56@64", (void *)now_stack, &was_stack },
		{ "colorWithName:displayGamut:deviceIdiom:appearanceName:", "@48@0:8@16q24q32@40", (void *)now_colour, &was_colour },
		{ "gradientWithName:displayGamut:deviceIdiom:appearanceName:", "@48@0:8@16q24q32@40", (void *)now_gradient, &was_gradient },
	};
	Class catalogue = objc_getClass("CUICatalog");

	if (catalogue == Nil || getenv("HAKIOS_P3_PICTURES_OFF") != NULL) {
		return;
	}
	for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		Method m = class_getInstanceMethod(catalogue, sel_registerName(methods[i].name));
		const char *types = m != NULL ? method_getTypeEncoding(m) : NULL;

		if (types != NULL && strcmp(types, methods[i].types) == 0) {
			*(IMP *)methods[i].was = method_getImplementation(m);
			method_setImplementation(m, (IMP)methods[i].now);
		}
	}
}
