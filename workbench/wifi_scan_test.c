/*
 * What a scan makes of the beacons it hears (drivers/board/PeachWmi.c, compiled as it is into a host program): a strong AP
 * is heard on the channels next to its own as well, far weaker. The network must be told on the channel its beacon says it
 * is on, whichever of the two is heard last, or a join goes to a channel where nobody answers (a Xiaomi 17 Pro, 2026-12-22:
 * a router beside the phone, on 5180, taken for 5240 at -84 dBm).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/board/PeachWmi.c"

/* what the driver calls and a beacon never reaches */
int peach_htc_poll(PeachHtc *h) { (void)h; abort(); }
int peach_htc_send(PeachHtc *h, unsigned s, const void *p, size_t n) { (void)h; (void)s; (void)p; (void)n; abort(); }
int peach_htt_setup_ring(PeachHtt *h, const PeachHttRing *r) { (void)h; (void)r; abort(); }
const PeachHttPeer *peach_htt_peer(const PeachHtt *h, unsigned v, const unsigned char m[6]) { (void)h; (void)v; (void)m; abort(); }

static PeachHtc htc;
static PeachWmi w;
static unsigned failures;

static uint64_t
now(void *context)
{
	(void)context;
	return 1000;
}

#define CHECK(x) do { if (!(x)) { failures++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

static void
start(void)
{
	static const unsigned channels[] = {2412, 2437, 2484, 5180, 5200, 5220, 5240, 5745, 5785};

	memset(&w, 0, sizeof(w));
	w.htc = &htc;
	htc.ops.now_us = now;
	w.radio.valid = 1;
	w.scan_active = w.scan_sent = 1;
	for (unsigned i = 0; i < sizeof(channels) / sizeof(channels[0]); i++) {
		w.channels[w.channel_count++].frequency = channels[i];
	}
}

/* a beacon heard on `heard`; ds and ht: the channel it names in each element (0: no such element) */
static void
beacon(unsigned char ap, unsigned heard, int rssi, unsigned ds, unsigned ht)
{
	unsigned char p[400] = {0}, *f = p + 72 + 4;
	unsigned n = 36;

	f[0] = 0x80;
	memset(f + 4, 0xff, 6);
	f[10] = f[16] = 0x02;
	f[15] = f[21] = ap;
	f[32] = 100;
	f[n++] = 0; f[n++] = 4; memcpy(f + n, "test", 4); n += 4;
	if (ds) { f[n++] = 3; f[n++] = 1; f[n++] = (unsigned char)ds; }
	if (ht) { f[n++] = 61; f[n++] = 22; f[n] = (unsigned char)ht; n += 22; }
	p32(p, (uint32_t)TAG_MGMT << 16 | 68);
	p32(p + 20, n);
	p32(p + 48, (uint32_t)rssi);
	p32(p + 68, heard);
	p32(p + 72, 17u << 16 | ((n + 3) & ~3u));
	management_event(&w, p, 76 + ((n + 3) & ~3u));
	CHECK(!w.error);
}

int
main(void)
{
	/* the router of that day: its own channel first, the leak last */
	start();
	beacon(1, 5180, -30, 0, 36);
	beacon(1, 5240, -84, 0, 36);
	CHECK(w.bss_count == 1 && w.bss[0].frequency == 5180 && w.bss[0].rssi == -30 && !w.bss[0].leaked);

	/* the leak first */
	start();
	beacon(1, 5220, -84, 0, 48);
	CHECK(w.bss_count == 1 && w.bss[0].frequency == 5240 && w.bss[0].leaked);
	beacon(1, 5240, -31, 0, 48);
	CHECK(w.bss_count == 1 && w.bss[0].frequency == 5240 && w.bss[0].rssi == -31 && !w.bss[0].leaked);

	/* only the leak: still the right channel to join on */
	start();
	beacon(1, 5240, -84, 0, 36);
	CHECK(w.bss_count == 1 && w.bss[0].frequency == 5180 && w.bss[0].leaked);

	/* 2.4 GHz: the DS set, channel 14, and HT over DS */
	start();
	beacon(1, 2412, -50, 6, 0);
	beacon(2, 2484, -50, 14, 0);
	beacon(3, 2437, -50, 1, 6);
	CHECK(w.bss_count == 3 && w.bss[0].frequency == 2437 && w.bss[1].frequency == 2484 && w.bss[2].frequency == 2437);
	CHECK(!w.bss[1].leaked && !w.bss[2].leaked);

	/* nothing said, or nonsense: where it was heard */
	start();
	beacon(1, 5745, -60, 0, 0);
	beacon(2, 5785, -60, 0, 255);
	CHECK(w.bss_count == 2 && w.bss[0].frequency == 5745 && w.bss[1].frequency == 5785);

	/* its own channel is not among ours: not told */
	start();
	beacon(1, 5180, -84, 0, 60);
	CHECK(w.bss_count == 0);

	/* two networks beside each other stay two */
	start();
	beacon(1, 5180, -30, 0, 36);
	beacon(2, 5240, -40, 0, 48);
	CHECK(w.bss_count == 2 && w.bss[0].frequency == 5180 && w.bss[1].frequency == 5240 && w.bss[1].rssi == -40);

	printf("wifi_scan_test: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
