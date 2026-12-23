/*
 * What a scan makes of the beacons it hears (drivers/board/PeachWmi.c, compiled as it is into a host program): a strong AP
 * is heard on the channels next to its own as well, far weaker. The network must be told on the channel its beacon says it
 * is on, whichever of the two is heard last, or a join goes to a channel where nobody answers (a Xiaomi 17 Pro, 2026-12-22:
 * a router beside the phone, on 5180, taken for 5240 at -84 dBm).
 *
 * Then scans of the channels asked for alone (boot-arg wifi_scan_fast), against a model of the firmware that answers a scan command
 * with what is on the air on the channels it names: which channels are sent, on which of them it is asked to transmit, what of
 * the networks heard before is kept, and (pk_scan.h) which requests are answered without a scan.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/board/PeachWmi.c"
#include "../drivers/board/pk_scan.h"

/* the firmware's end of the commands: the model below */
static int model_poll(void);
static int model_send(const unsigned char *p, size_t n);
int peach_htc_poll(PeachHtc *h) { (void)h; return model_poll(); }
int peach_htc_send(PeachHtc *h, unsigned s, const void *p, size_t n) { (void)h; (void)s; return model_send(p, n); }
/* what the driver calls and a scan never reaches */
int peach_htt_setup_ring(PeachHtt *h, const PeachHttRing *r) { (void)h; (void)r; abort(); }
const PeachHttPeer *peach_htt_peer(const PeachHtt *h, unsigned v, const unsigned char m[6]) { (void)h; (void)v; (void)m; abort(); }

static PeachHtc htc;
static PeachWmi w;
static unsigned failures;

static uint64_t clock_us = 1000;

static uint64_t
now(void *context)
{
	(void)context;
	return clock_us;
}

static void
sleeps(void *context, unsigned us)
{
	(void)context;
	clock_us += us;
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

/* a beacon (0x80) or a probe response (0x50) heard on `heard`; ds and ht: the channel it names in each element (0: no such element) */
static void
frame(unsigned char kind, unsigned char ap, unsigned heard, int rssi, unsigned ds, unsigned ht)
{
	unsigned char p[400] = {0}, *f = p + 72 + 4;
	unsigned n = 36;

	f[0] = kind;
	memset(f + 4, 0xff, 6);
	f[10] = f[16] = 0x02;
	f[15] = f[21] = ap;
	f[32] = 100;
	f[n++] = 0; f[n++] = 4; memcpy(f + n, "test", 4); n += 4;
	if (ds) { f[n++] = 3; f[n++] = 1; f[n++] = (unsigned char)ds; }
	if (ht) { f[n++] = 61; f[n++] = 22; f[n] = (unsigned char)ht; n += 22; }
	if (kind == 0x80 && w.scan_mask) { f[n++] = 5; f[n++] = 4; f[n + 1] = 3; n += 4; }      /* TIM, DTIM period 3 */
	p32(p, (uint32_t)TAG_MGMT << 16 | 68);
	p32(p + 20, n);
	p32(p + 48, (uint32_t)rssi);
	p32(p + 68, heard);
	p32(p + 72, 17u << 16 | ((n + 3) & ~3u));
	management_event(&w, p, 76 + ((n + 3) & ~3u));
	CHECK(!w.error);
}

static void
beacon(unsigned char ap, unsigned heard, int rssi, unsigned ds, unsigned ht)
{
	frame(0x80, ap, heard, rssi, ds, ht);
}

/* ---- the firmware, as far as a scan needs it ---- */

static struct { unsigned char ap; unsigned heard; int rssi; unsigned channel, silent; } air[8];  /* silent: no beacon while listened for */
static unsigned air_count;
static struct { unsigned count, mhz[64], flags, dwell, names, name_bytes; char name[33]; } scans[8];  /* as commanded */
static unsigned scan_count, scan_answered, fail_scan;
static volatile unsigned stop;          /* the scan is to end: set by the model as the pass stop_at begins (from 1; 0: never) */
static unsigned stop_at, stops_sent, stop_reason;
static unsigned list_active[64], list_active_count, list_count;         /* the channel list: those not marked passive */

static void
scan_says(unsigned event, unsigned reason)
{
	unsigned char p[28] = {0};

	p32(p, (uint32_t)TAG_SCAN_EVENT << 16 | 24);
	p32(p + 4, event); p32(p + 8, reason); p32(p + 16, w.scan_requestor); p32(p + 20, w.scan_id);
	(void)scan_event(&w, p);
}

static int
model_send(const unsigned char *p, size_t n)
{
	unsigned id = u32(p);

	p += 4;
	CHECK(tlvs_valid(p, n - 4));
	if (id == 0x3003) {
		list_active_count = 0;
		list_count = u32(p + 4);
		for (unsigned i = 0; i < list_count; i++) {
			const unsigned char *c = p + 20 + i * 28;

			if (!(u32(c + 16) & 1u << 7)) {
				list_active[list_active_count++] = u32(c + 4);
			}
		}
	} else if (id == 0x3001) {
		const unsigned char *t = p + 172;

		CHECK(scan_count < 8);
		scans[scan_count].count = u32(p + 68);
		scans[scan_count].flags = u32(p + 60);
		scans[scan_count].dwell = u32(p + 24);
		scans[scan_count].names = u32(p + 76);
		for (unsigned i = 0; i < scans[scan_count].count; i++) {
			scans[scan_count].mhz[i] = u32(t + 4 + 4 * i);
		}
		t += 4 + 4 * scans[scan_count].count;
		CHECK(u32(t) == (19u << 16 | scans[scan_count].names * 36));    /* the names, and the broadcast address behind them */
		if (scans[scan_count].names == 2) {
			CHECK(u32(t + 4) == 0);
			scans[scan_count].name_bytes = u32(t + 40);
			memcpy(scans[scan_count].name, t + 44, 32);
		}
		CHECK(u32(t + 4 + 36 * scans[scan_count].names) == (19u << 16 | 8) && t[8 + 36 * scans[scan_count].names] == 0xff);
		scan_count++;
	} else if (id == 0x3002) {
		CHECK(n == 28 && u32(p) == (78u << 16 | 20) && u32(p + 4) == w.scan_requestor && u32(p + 8) == w.scan_id && u32(p + 12) == 0);
		stops_sent++;
	} else {
		CHECK(!"a command not expected");
	}
	return 0;
}

static int
model_poll(void)
{
	static unsigned under_way;
	unsigned at = scan_answered;

	if (under_way && stops_sent) {          /* the pass that was to end: its last event */
		under_way = 0;
		scan_says(2, stop_reason);
		return 0;
	}
	if (at == scan_count || !w.scan_sent) {
		return 0;
	}
	scan_answered++;
	scan_says(1, 0);
	if (stop_at == at + 1) {                /* the first of its channels alone is heard */
		for (unsigned i = 0; i < air_count; i++) {
			if (air[i].heard == scans[at].mhz[0]) {
				beacon(air[i].ap, air[i].heard, air[i].rssi, 0, air[i].channel);
			}
		}
		stop = under_way = 1;
		return 0;
	}
	clock_us += scans[at].count * scans[at].dwell * 1000ull;
	for (unsigned i = 0; i < air_count; i++) {
		for (unsigned k = 0; k < scans[at].count; k++) {
			if (scans[at].mhz[k] == air[i].heard && !(scans[at].flags & 1)) {
				frame(0x50, air[i].ap, air[i].heard, air[i].rssi, 0, air[i].channel);
			} else if (scans[at].mhz[k] == air[i].heard && !air[i].silent) {
				beacon(air[i].ap, air[i].heard, air[i].rssi, 0, air[i].channel);
			}
		}
	}
	scan_says(2, fail_scan ? 4 : 0);
	clock_us += 5000;
	return 0;
}

static void
hears(unsigned char ap, unsigned heard, int rssi, unsigned channel)
{
	air[air_count].ap = ap;
	air[air_count].heard = heard;
	air[air_count].rssi = rssi;
	air[air_count].silent = 0;
	air[air_count++].channel = channel;
}

/* a radio that is up, with the country's rules: passive only, radar, and one that forgets to say radar */
static void
radio(void)
{
	static const struct { unsigned low, high, flags; } rules[] = {
		{ 2402, 2472, 0 }, { 2457, 2482, 2 }, { 5170, 5250, 0x10 }, { 5250, 5330, 8 }, { 5490, 5730, 0 }, { 5735, 5835, 0 },
	};
	PeachWmiRegDomain *r;

	memset(&w, 0, sizeof(w));
	w.htc = &htc;
	htc.ops.now_us = now;
	htc.ops.sleep_us = sleeps;
	w.phase = 2;
	w.ready = w.vdev_sent = 1;
	w.radio = (PeachWmiRadio){ .valid = 1, .bands = 3, .low_2g = 2412, .high_2g = 2484, .low_5g = 5180, .high_5g = 5885 };
	r = &w.regulatory[0];
	r->valid = r->generation = 1;
	r->count_2g = 2;
	r->count_5g = 4;
	for (unsigned i = 0; i < 6; i++) {
		r->rules[i] = (PeachWmiRegRule){ rules[i].low | rules[i].high << 16, 80 | 20u << 16, rules[i].flags };
	}
	air_count = scan_count = scan_answered = fail_scan = stop_at = stops_sent = stop = 0;
	clock_us += 100000000;
}

static const PeachWmiBss *
held(unsigned char ap)
{
	for (unsigned i = 0; i < w.bss_count; i++) {
		if (w.bss[i].bssid[5] == ap) {
			return &w.bss[i];
		}
	}
	return NULL;
}

static bool
scanned(unsigned at, unsigned mhz)
{
	for (unsigned k = 0; k < scans[at].count; k++) {
		if (scans[at].mhz[k] == mhz) {
			return true;
		}
	}
	return false;
}

static void
scans_of_some_channels(void)
{
	static const uint16_t batch1[] = { 2412, 2437 }, batch2[] = { 5180, 5260, 5180 }, other[] = { 5865, 6000 };
	PeachWmiScanAsk ask = { batch1, 2, 0, 0, "" };
	PeachWmiScanDone done;

	/* the scan there always was: every channel, listened to, a band at a time */
	radio();
	hears(1, 2437, -50, 6);
	hears(2, 5180, -60, 36);
	CHECK(peach_wmi_passive_scan(&w) == 0 && scan_count == 2 && w.bss_count == 2 && list_active_count == 0);
	CHECK(scans[0].count == 13 && scans[0].flags == 0x31 && scans[0].dwell == 220 && scans[0].names == 0);
	CHECK(scans[1].count == list_count - 13 && scans[1].flags == 0x31 && scanned(1, 5180) && scanned(1, 5260));

	/* two channels: only they are sent, listened to as long as in any scan but the first; the 5 GHz network stays */
	scan_count = scan_answered = 0;
	clock_us += 1000000;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scan_count == 1);
	CHECK(scans[0].count == 2 && scanned(0, 2412) && scanned(0, 2437) && scans[0].flags == 0x21 && scans[0].dwell == 130);
	CHECK(done.asked == 0 && done.listened == 2 && done.kept == 1 && list_active_count == 0);
	CHECK(w.bss_count == 2 && held(1) && held(2) && w.scan_done && w.scan_finished && !w.scan_active);

	/* gone from a channel that is scanned: forgotten; on the others not */
	air_count = 0;
	hears(3, 5180, -70, 36);
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && !held(1) && held(2) && w.bss_count == 1);
	/* the other batch, one of them twice in the list, one with radar: listened to, 180 ms */
	ask.frequencies = batch2;
	ask.frequency_count = 3;
	scan_count = scan_answered = 0;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scan_count == 1 && scans[0].count == 2 && scans[0].dwell == 180);
	CHECK(done.listened == 2 && !held(2) && held(3) && done.kept == 0);

	/* channels that are not ours: nothing is sent, and what is held stands, for a minute */
	ask.frequencies = other;
	ask.frequency_count = 2;
	scan_count = scan_answered = 0;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scan_count == 0 && done.listened == 0 && held(3) && w.scan_done);
	clock_us += PEACH_WMI_HELD_US + 1000000;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && w.bss_count == 0);

	/* the firmware gives up: as after the scan there always was, nothing is held and no join can take it for a list */
	ask.frequencies = batch2;
	fail_scan = 1;
	CHECK(peach_wmi_scan(&w, &ask, &done) == PeachWmiScanFailed && !w.scan_done && w.bss_count == 0 && !w.error);
	fail_scan = 0;
	CHECK(peach_wmi_passive_scan(&w) == 0 && w.bss_count == 1 && w.scan_mask == 0 && w.scan_began_us == 0);
}

/* what a scan of some channels makes of beacons heard beside their own, with older entries in the list */
static void
leaks_and_older_entries(void)
{
	static const uint16_t c40[] = { 5200 }, both[] = { 5180, 5200 };
	PeachWmiScanAsk ask = { c40, 1, 0, 0, "" };
	PeachWmiScanDone done;

	radio();
	hears(1, 5180, -40, 36);
	CHECK(peach_wmi_passive_scan(&w) == 0 && held(1)->rssi == -40);
	/* heard on 5200, its own 5180 not scanned: what its own channel said stands */
	air_count = 0;
	hears(1, 5200, -80, 36);
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && held(1) && held(1)->rssi == -40 && held(1)->frequency == 5180 && done.kept == 1);
	/* its own channel scanned too, and only the leak heard: an older word does not stand against it */
	ask.frequencies = both;
	ask.frequency_count = 2;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && held(1) && held(1)->rssi == -80 && held(1)->leaked && held(1)->frequency == 5180);
	/* it moved to another channel, weaker there than the entry kept: told where it is now */
	air_count = 0;
	hears(1, 5180, -40, 36);
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && held(1)->rssi == -40 && !held(1)->leaked);
	air_count = 0;
	hears(1, 5200, -70, 40);
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && w.bss_count == 1 && held(1)->frequency == 5200 && held(1)->rssi == -70);
}

/* asking: only where nothing speaks against it, and everything else is listened to */
static void
scans_that_ask(void)
{
	static const uint16_t some[] = { 2412, 2467, 5180, 5260, 5500, 5745 }, one[] = { 5180 };
	PeachWmiScanAsk ask = { some, 6, 1, 4, "cafe" };
	PeachWmiScanDone done;

	radio();
	hears(1, 5180, -40, 36);
	hears(2, 5500, -50, 100);
	air[0].silent = 1;                      /* (its beacons are missed: heard by its answers alone) */
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && done.asked == 3 && done.listened == 3 && scan_count == 4);
	CHECK(scans[0].count == 1 && scanned(0, 2412) && scans[0].flags == 0x1002c && scans[0].dwell == 50);
	CHECK(scans[1].count == 1 && scanned(1, 2467) && scans[1].flags == 0x21 && scans[1].dwell == 130 && scans[1].names == 0);
	CHECK(scans[2].count == 2 && scanned(2, 5180) && scanned(2, 5745) && scans[2].flags == 0x10028);
	CHECK(scans[3].count == 2 && scanned(3, 5260) && scanned(3, 5500) && scans[3].flags == 0x21 && scans[3].dwell == 180);
	CHECK(scans[2].names == 2 && scans[2].name_bytes == 4 && !memcmp(scans[2].name, "cafe", 5));
	/* the list the firmware keeps: active on 1 to 11, 36 to 48 and 149 to 165 alone, never from 5250 to 5730 */
	for (unsigned i = 0; i < list_active_count; i++) {
		CHECK(list_active[i] < 2467 || (list_active[i] >= 5180 && list_active[i] < 5250) || list_active[i] > 5730);
	}
	CHECK(list_active_count == 11 + 4 + 5);
	/* an answer has no DTIM period, a beacon has: listened to, the entry is whole */
	CHECK(held(1) && held(1)->dtim_period == 0 && held(2) && held(2)->dtim_period == 3);
	air[0].silent = 0;
	ask = (PeachWmiScanAsk){ one, 1, 0, 0, "" };
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && held(1) && held(1)->dtim_period == 3 && list_active_count == 0);
	/* and answers after it do not take that away */
	ask.active = 1;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scans[scan_count - 1].names == 1 && held(1)->dtim_period == 3);

	/* no channel named: every one, asked where allowed */
	scan_count = scan_answered = 0;
	ask.frequency_count = 0;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && done.asked == 20 && done.asked + done.listened == list_count && scan_count == 4);
	/* nothing of it is left for the next: the scan there always was only listens */
	CHECK(peach_wmi_passive_scan(&w) == 0 && list_active_count == 0 && (scans[scan_count - 1].flags & 1));
}

/* a scan that is to end (wifi_ioc_more): the firmware is told once, its last event waited for, and nothing held is lost */
static void
scans_stopped_early(void)
{
	PeachWmiScanAsk ask = { NULL, 0, 0, 0, "" };
	PeachWmiScanDone done;

	radio();
	hears(1, 2412, -50, 1);
	hears(2, 2437, -50, 6);
	hears(3, 5180, -50, 36);
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && w.bss_count == 3 && !w.scan_stopped);
	/* nobody may stop it: the word is not looked at */
	stop = 1;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && stops_sent == 0 && !w.scan_stopped);
	stop = 0;
	w.scan_stop = &stop;
	air_count = 0;
	hears(4, 2412, -45, 1);
	for (unsigned i = 0; i < 2; i++) {
		scan_count = scan_answered = stops_sent = stop = 0;
		stop_at = 1;
		stop_reason = !i;               /* (1: cancelled; 0: it was over just then) */
		CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scan_count == 1 && stops_sent == 1 && w.scan_stopped);
		CHECK(w.scan_done && w.scan_finished && !w.scan_active && !w.error && w.bss_count == 4 && held(1) && held(3) && held(4));
	}
	/* in the second of its passes; and before the first, when nothing is sent */
	scan_count = scan_answered = stops_sent = stop = 0;
	stop_at = 2;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scan_count == 2 && stops_sent == 1 && w.scan_done);
	scan_count = scan_answered = stops_sent = stop_at = 0;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scan_count == 0 && stops_sent == 0 && w.scan_done && held(3));
	/* the next is whole again */
	stop = 0;
	CHECK(peach_wmi_scan(&w, &ask, &done) == 0 && scan_count == 2 && !w.scan_stopped && w.bss_count == 1 && held(4));
}

/* which requests are answered without a scan */
static void
which_go_on_the_air(void)
{
	static const uint16_t a[] = { 2412, 2437 }, b[] = { 5180 }, ab[] = { 2437, 5180 };
	static struct pk_air on;
	const uint64_t s = 1000000;

	CHECK(!pk_air_recent(&on, a, 2, 100 * s, 10 * s) && !pk_air_recent(&on, NULL, 0, 100 * s, 10 * s));
	pk_air_mark(&on, a, 2, 100 * s);
	CHECK(pk_air_recent(&on, a, 2, 109 * s, 10 * s) && !pk_air_recent(&on, a, 2, 110 * s, 10 * s));
	CHECK(!pk_air_recent(&on, b, 1, 101 * s, 10 * s) && !pk_air_recent(&on, ab, 2, 101 * s, 10 * s));
	CHECK(!pk_air_recent(&on, NULL, 0, 101 * s, 10 * s));           /* every channel: two of them are not that */
	pk_air_mark(&on, b, 1, 105 * s);
	CHECK(pk_air_recent(&on, ab, 2, 106 * s, 10 * s) && !pk_air_recent(&on, ab, 2, 112 * s, 10 * s));
	pk_air_mark(&on, NULL, 0, 200 * s);
	CHECK(pk_air_recent(&on, NULL, 0, 205 * s, 10 * s) && pk_air_recent(&on, b, 1, 205 * s, 10 * s));
	/* more channels than there is room for: the oldest makes way */
	for (uint16_t i = 0; i < 70; i++) {
		uint16_t mhz = (uint16_t)(3000 + i);

		pk_air_mark(&on, &mhz, 1, (300 + i) * s);
	}
	for (uint16_t i = 0; i < 70; i++) {
		uint16_t mhz = (uint16_t)(3000 + i);

		CHECK(pk_air_recent(&on, &mhz, 1, 370 * s, 100 * s) == (i >= 6));
	}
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

	scans_of_some_channels();
	leaks_and_older_entries();
	scans_that_ask();
	scans_stopped_early();
	which_go_on_the_air();

	printf("wifi_scan_test: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
