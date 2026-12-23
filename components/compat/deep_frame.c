/*
 * The window server (backboardd) drawing the screen in more than 8 bits of sRGB, or being kept from it (2026-12-22, boot-arg
 * hdr=N; without it, or with 0, nothing here does anything).
 *
 * On a display with more colours than sRGB (boot-arg gamut=p3) CoreAnimation draws the screen into 'w40a' or, for light above
 * white, half floats ('RGhA'), and which is decided by QuartzCore's framebuffer_pixel_format(): its own debugging options first,
 * read from the environment when the first of them is needed, then the preference CAEnableDeepFramebuffer. This display reads
 * half floats (board/backlight.c) and knows no way to read 'w40a'. So, before QuartzCore looks:
 *
 *   hdr=1  CAEnableDeepFramebuffer is false: iOS and its applications know a P3 display (with gamut=p3), the screen is drawn in
 *          8 bits as before; what sRGB does not have is cut off. (Set in backboardd's own preferences, where it stays until a run
 *          with hdr=2 or more takes it out; on an sRGB display it changes nothing. Not by interposing the reading function:
 *          QuartzCore's calls into CoreFoundation go straight there within the shared cache.)
 *   hdr=2  CA_FORCE_FP16_FRAMEBUFFER: half floats
 *   hdr=3  ... and CA_DISPLAY_EDR_HEADROOM=2: light up to twice white. Given here as a constant: on Apple's phones CoreBrightness
 *          gives it, as far as the panel's brightness leaves room above white
 *
 * The composited frame is sRGB's encoding and primaries all the same, going on below 0 and above 1 (compositing_color_space()).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* boot-arg hdr=N: a word of its own (0: not there) */
static unsigned
asked(void)
{
	char args[1024] = { 0 };
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return 0;
	}
	for (const char *at = args; (at = strstr(at, "hdr=")) != NULL; at += 4) {
		if (at == args || at[-1] == ' ') {
			return (unsigned)strtoul(at + 4, NULL, 0);
		}
	}
	return 0;
}

__attribute__((constructor)) static void
deep_frame(void)
{
	unsigned hdr;
	int console;

	if (strcmp(getprogname(), "backboardd") != 0 || (hdr = asked()) == 0) {
		return;
	}
	CFPreferencesSetAppValue(CFSTR("CAEnableDeepFramebuffer"), hdr == 1 ? kCFBooleanFalse : NULL, kCFPreferencesCurrentApplication);
	if (hdr >= 2) {
		setenv("CA_FORCE_FP16_FRAMEBUFFER", "1", 1);
	}
	if (hdr >= 3) {
		setenv("CA_DISPLAY_EDR_HEADROOM", "2", 1);
	}
	if ((console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		dprintf(console, "deep_frame: hdr=%u: the screen drawn in %s%s\n", hdr, hdr == 1 ? "8 bits" : "half floats",
		    hdr >= 3 ? ", EDR headroom 2" : "");
		close(console);
	}
}
