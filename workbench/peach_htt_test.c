/*
 * What the WCN7880's firmware tells the host unasked (drivers/board/PeachHtt.c, peach_htt_receive): a notice there is nothing to do for
 * does not end the link, and a message nobody knows still does.
 */
#include <stdio.h>
#include "PeachHtt.c"

static int failures;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__); failures++; } } while (0)

static PeachHtc htc;
static PeachHtt htt;
static unsigned said;

static void
says(void *context, const char *what, uint32_t a, uint32_t b)
{
	(void)context; (void)what; (void)a; (void)b;
	said++;
}

int peach_htc_send(PeachHtc *h, unsigned service, const void *p, size_t n) { (void)h; (void)service; (void)p; (void)n; return 0; }
int peach_htc_poll(PeachHtc *h) { (void)h; return 0; }

static int
told(const uint32_t *words, unsigned count)
{
	peach_htt_receive(&htt, words, count * 4);
	return htt.error;
}

static void
linked(void)
{
	const uint32_t version = 3u << 16 | 143u << 8;

	htc.ops.log = says;
	peach_htt_init(&htt, &htc);
	htt.requested = 1;
	CHECK(told(&version, 1) == 0 && htt.confirmed && htt.minor == 143, "the version is agreed on");
	said = 0;
}

int
main(void)
{
	const uint32_t opened = 0x00120005, closed = 0x00120006, unknown = 0x00120007, longer[2] = { 0x00120005, 0 };

	linked();
	for (int i = 0; i < 100; i++) {
		CHECK(told(&opened, 1) == 0 && told(&closed, 1) == 0, "a block-ack session opened and closed");
	}
	CHECK(said == 8, "said eight times and no more");
	CHECK(told(&unknown, 1) == PeachCeProtocol, "a message nobody knows");
	linked();
	CHECK(told(longer, 2) == PeachCeProtocol, "a notice of the wrong length");
	peach_htt_init(&htt, &htc);
	htt.requested = 1;
	CHECK(told(&opened, 1) == PeachCeProtocol, "a notice before the version");
	printf("peach_htt_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
