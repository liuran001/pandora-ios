/*
 * A join with the WCN7880's own core (drivers/board/PeachStation.c, PeachWmi.c), against a firmware and an access point played here:
 * which channel width, HT, VHT and HE it asks the firmware and the access point for, on 2.4 GHz and on 5 GHz.
 */
#include <stdio.h>
#include <stdlib.h>
#include "PeachStation.c"

static int failures;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s: %s (%s:%d)\n", now_testing, what, __FILE__, __LINE__); failures++; } } while (0)
static const char *now_testing;

struct air {
	unsigned five, width, center;   /* the access point's band, its VHT operation: width and first middle */
	unsigned answers_vht, answers_he, rule_80;
};
static struct air air;
static PeachWmi wmi;
static PeachHtc htc;
static PeachHtt htt;
static PeachRx rx;
static PeachTx tx;
static PeachStation station;
static PeachHttPeer peer;
static uint64_t clock_us;
static int tx_done;
static unsigned char memory[8192] __attribute__((aligned(4096)));
static unsigned char start[2048], assoc[2048], request[600];
static const unsigned char ap[6] = { 2, 1, 1, 1, 1, 1 };

static unsigned word(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t t_now(void *c) { (void)c; return clock_us += 10; }
static void t_sleep(void *c, unsigned us) { (void)c; clock_us += us; }
static void t_log(void *c, const char *s, uint32_t a, uint32_t b) { (void)c; (void)s; (void)a; (void)b; }
static void t_barrier(void *c) { (void)c; }
static int
t_allocate(void *c, size_t n, PeachMhiDma *d)
{
	(void)c; (void)n;
	d->bytes = memory; d->iova = 0x1000; d->capacity = 4096;
	return 0;
}

/* an element of LENGTH bytes that begins with these */
static unsigned
element(unsigned char *out, unsigned tag, unsigned length, const char *bytes, unsigned n)
{
	memset(out, 0, length + 2);
	out[0] = (unsigned char)tag; out[1] = (unsigned char)length;
	memcpy(out + 2, bytes, n);
	return length + 2;
}
#define ELEMENT(tag, length, bytes) n += element(out + n, tag, length, bytes, sizeof(bytes) - 1)

/* what the access point says of itself, in its beacon or in its answer: 4 streams, 160 MHz around the first 80 */
static unsigned
elements(unsigned char *out, int answer)
{
	unsigned n = 0;

	if (!answer) {
		ELEMENT(0, 4, "Test");
	}
	ELEMENT(1, 8, "\x8c\x12\x98\x24\xb0\x48\x60\x6c");
	if (!answer) {
		ELEMENT(48, 20, "\x01\0\0\x0f\xac\x04\x01\0\0\x0f\xac\x04\x01\0\0\x0f\xac\x02\x8c\0");
	}
	ELEMENT(45, 26, "\xef\x09\x17\xff\xff\xff\xff");
	if (air.five) {
		ELEMENT(61, 22, "\x64\x05");
	} else {
		ELEMENT(61, 22, "\x0b\0");
	}
	if (air.five && (!answer || air.answers_vht)) {
		char op[5] = { (char)air.width, (char)air.center, 114, '\xaa', '\xff' };

		ELEMENT(191, 12, "\xb2\x79\x8b\x0f\xaa\xff\0\0\xaa\xff\0\x20");
		n += element(out + n, 192, 5, op, 5);
	}
	if (!answer || air.answers_he) {
		ELEMENT(255, 30, "\x23\0\x01\x12\x08\x10\0\x4c\x20\x42\xc0\x6f\x1b\x95\x18\0\xcc\0\xaa\xff\xaa\xff\xaa\xff\xaa\xff\x7b\x1c\xc7");
		ELEMENT(255, 7, "\x24\x04\0\x01\x0a\xfc\xff");
	}
	ELEMENT(221, 24, "\0\x50\xf2\x02\x01\x01\x80\0\x03\xa4\0\0\x27\xa4\0\0\x42\x43\x5e\0\x62\x32\x2f\0");
	return n;
}

static void
answer(const unsigned char *frame, unsigned bytes)
{
	PeachWmiMgmt *m = &wmi.mgmt[(wmi.mgmt_head + wmi.mgmt_count++) % PEACH_WMI_MGMT_FRAMES];

	memcpy(m->frame, frame, bytes);
	m->bytes = bytes;
	m->frequency = air.five ? 5500 : 2462;
}

/* the firmware: a command arrives */
int
peach_htc_send(PeachHtc *h, unsigned service, const void *bytes, size_t n)
{
	const unsigned char *c = bytes;
	unsigned id = word(c);

	(void)h; (void)service;
	if (id == 0x5003) {
		memcpy(start, c + 4, n - 4);
		wmi.vdev_started = 1;
	} else if (id == 0x6005) {
		memcpy(assoc, c + 4, n - 4);
	} else if (id == 0x7008) {
		unsigned char r[700] = { 0 };

		tx_done = 1;
		memcpy(r + 4, wmi.mac, 6); memcpy(r + 10, ap, 6); memcpy(r + 16, ap, 6);
		if (memory[0] == 0xb0) {
			r[0] = 0xb0; r[26] = 2;
			answer(r, 30);
		} else {
			memcpy(request, memory, sizeof(request));
			r[0] = 0x10; r[24] = r[25] = 0x11; r[28] = 1; r[29] = 0xc0;
			answer(r, 30 + elements(r + 30, 1));
		}
	}
	for (unsigned i = 0; i < PEACH_WMI_PEERS; i++) {
		wmi.peers[i].create_confirmed |= id == 0x6001 && wmi.peers[i].used;
		wmi.peers[i].assoc_confirmed |= id == 0x6005;
	}
	return 0;
}
int
peach_htc_poll(PeachHtc *h)
{
	(void)h;
	if (tx_done) {
		tx_done = 0;
		wmi.mgmt_done = 1; wmi.mgmt_status = 0; wmi.mgmt_in_flight = 0;
	}
	return 0;
}
const PeachHttPeer *peach_htt_peer(const PeachHtt *h, unsigned v, const unsigned char m[6]) { (void)h; (void)v; (void)m; return &peer; }
PeachMhiDma
peach_rx_queue(const PeachRx *r, unsigned tid)
{
	(void)r; (void)tid;
	return (PeachMhiDma){ .bytes = memory + 4096, .iova = 0x2000, .capacity = 4096 };
}
int peach_tx_authorize(PeachTx *t, unsigned on) { (void)t; (void)on; return 0; }
int peach_tx_bind(PeachTx *t, unsigned v, const unsigned char m[6]) { (void)t; (void)v; (void)m; return 0; }

/* the element TAG (EXT: of an extended one) of the request sent to the access point */
static const unsigned char *
asked(unsigned tag, unsigned ext)
{
	for (const unsigned char *p = request + 28; p[1] != 0; p += p[1] + 2) {
		if (p[0] == tag && (tag != 255 || p[2] == ext)) {
			return p;
		}
	}
	return NULL;
}

static void
join(const char *what, struct air a)
{
	PeachWmiRegDomain *r = &wmi.regulatory[0];
	PeachWmiBss *b = &wmi.bss[0];

	now_testing = what;
	air = a;
	memset(&wmi, 0, sizeof(wmi)); memset(&station, 0, sizeof(station));
	memset(start, 0, sizeof(start)); memset(assoc, 0, sizeof(assoc)); memset(request, 0, sizeof(request));
	htc.ops.now_us = t_now; htc.ops.sleep_us = t_sleep;
	wmi.htc = &htc;
	wmi.ops.allocate = t_allocate; wmi.ops.barrier = t_barrier; wmi.ops.log = t_log; wmi.ops.iova_bytes = 1u << 30;
	memset(wmi.services, 0xff, sizeof(wmi.services));
	memcpy(wmi.mac, "\2\3\4\5\6\7", 6);
	wmi.ready = wmi.vdev_sent = wmi.scan_done = 1;
	wmi.phase = 2;
	wmi.radio = (PeachWmiRadio){ .valid = 1, .pdev = 1, .bands = 3, .low_2g = 2402, .high_2g = 2482, .low_5g = 5170, .high_5g = 5885 };
	wmi.scan_reg_generation = 1;
	r->valid = r->generation = r->count_2g = r->count_5g = 1;
	r->rules[0].frequencies = 2402 | 2482u << 16; r->rules[0].bandwidth_power = 40 | 20 << 16;
	r->rules[1].frequencies = 5490 | 5710u << 16; r->rules[1].bandwidth_power = (a.rule_80 ? 160 : 40) | 30 << 16;
	wmi.channel_count = wmi.bss_count = 1;
	wmi.channels[0] = (PeachWmiScanChannel){ a.five ? 5500 : 2462, a.five ? 2 : 0, 30, 0 };
	b->frequency = wmi.channels[0].frequency;
	b->dtim_period = 3; b->beacon_interval = 100; b->capability = 0x1111; b->rssi = -60;
	memcpy(b->bssid, ap, 6);
	b->ssid_bytes = 4; memcpy(b->ssid, "Test", 4);
	b->ie_bytes = elements(b->ies, 0);
	peer.mapped = peer.ast_valid = peer.hash_valid = 1; peer.generation = 7;
	memcpy(peer.mac, ap, 6);
	station.wmi = &wmi; station.htt = &htt; station.rx = &rx; station.tx = &tx;
	CHECK(peach_station_associate(&station, 0, PeachStationWpa2Psk) == 0, "joined");
	CHECK(station.association.ht && station.association.ht_nss == 2, "HT, two streams");
}
/* the firmware's channel (its middle, its mode), the access point's mode, and which of 40 and 80 MHz and VHT its flags have */
static void
expect(unsigned middle, unsigned mode, unsigned ap_mode, unsigned wide)
{
	CHECK(word(start + 144) == (air.five ? 5500u : 2462u), "the channel");
	CHECK(word(start + 148) == middle, "the channel's middle");
	CHECK((word(start + 156) & 63) == mode, "the channel's mode");
	CHECK(word(assoc + 60) == ap_mode, "the access point's mode");
	CHECK((word(assoc + 24) & 0x06002000) == (wide ? 0x06002000 : 0), "VHT, 40 and 80 MHz");
}
static void
offered(unsigned wide)
{
	const unsigned char *ht = asked(45, 0), *he = asked(255, 35);

	CHECK(ht != NULL && !!(ht[2] & 2) == wide, "40 MHz offered");
	CHECK(!!asked(191, 0) == wide, "VHT offered");
	CHECK(he != NULL && !!(he[9] & 4) == wide, "HE's 80 MHz offered");
}

int
main(void)
{
	const struct air wide = { 1, 1, 106, 1, 1, 1 };
	struct air a;

	join("2.4 GHz", (struct air){ 0, 0, 0, 1, 1, 1 });
	expect(2462, 21, 21, 0); offered(0);

	join("80 MHz with HE", wide);
	expect(5530, 18, 18, 1); offered(1);
	CHECK(station.association.vht_nss == 2 && station.association.he_nss == 2, "two streams");
	CHECK(word(assoc + 56) == 0x0f8b79b2, "the access point's VHT capabilities");

	a = wide; a.answers_he = 0;
	join("80 MHz, no HE in the answer", a);
	expect(5530, 18, 10, 1);

	a = wide; a.answers_vht = 0;
	join("80 MHz, no VHT in the answer", a);
	expect(5530, 18, 4, 0);
	CHECK(!station.association.he, "no HE without VHT");

	a = wide; a.width = 0;
	join("an access point with 40 MHz", a);
	expect(5500, 16, 16, 0); offered(0);

	a = wide; a.center = 122;
	join("a middle that is not this channel's", a);
	expect(5500, 16, 16, 0);

	a = wide; a.rule_80 = 0;
	join("a country without 80 MHz here", a);
	expect(5500, 16, 16, 0); offered(0);

	peach_station_wide_enable = 0;
	join("nw_pk_80=0", wide);
	expect(5500, 16, 16, 0); offered(0);

	printf(failures ? "%d failures\n" : "a join's width, HT, VHT and HE: ok\n", failures);
	return failures != 0;
}
