/*
 * Personal Hotspot's access point on the radio (drivers/board/pk_hotspot.h over PeachWmi.c and hotspot_core.c, compiled as they
 * are into a host program), against a model of the firmware: every command is parsed as the firmware would, and answered. The
 * client is hotspot_core_test.c's. What the real firmware makes of the commands only the phone can say.
 */
#define main hotspot_core_main
#include "hotspot_core_test.c"
#undef main
#include <errno.h>
#include <stdarg.h>
#include "../drivers/board/PeachWmi.c"
#include "../drivers/board/PeachTx.h"
#include "../drivers/board/PeachRx.h"

/* ---- the kernel and pk.c, as much as pk_hotspot.h uses ---- */

#define LCK_GRP_DECLARE(name, text) int name __attribute__((unused))
#define LCK_MTX_DECLARE(name, group) int name
#define HAKIOS_NET_FRAME_MAX 1514
#define Z_WAITOK 0
#define Z_ZERO 0
#define kalloc_data(size, flags) calloc(1, (size))
#define memset_s(to, room, value, length) memset(to, value, length)
#define WIFI_TRY(expr) do { int err_ = (expr); if (err_) return err_; } while (0)
typedef unsigned u_int;

static int lock_depth;
static void lck_mtx_lock(int *l) { (void)l; CHECK(lock_depth++ == 0); }
static void lck_mtx_unlock(int *l) { (void)l; CHECK(--lock_depth == 0); }
static void read_random(void *to, u_int length) { random_bytes(NULL, to, length); }

static unsigned boot_arg = 1, chatty;
static unsigned pk_arg(const char *name, unsigned otherwise) { return strcmp(name, "hotspot") == 0 ? boot_arg : otherwise; }

/* (no format check: the kernel's uint64_t is a long long) */
static void
pk_note(const char *format, ...)
{
	va_list arguments;

	if (chatty) {
		va_start(arguments, format);
		vprintf(format, arguments);
		va_end(arguments);
		puts("");
	}
}

enum { PeachNetReady = 2 };
static PeachHtc wifi_htc;
static PeachHtt wifi_htt;
static PeachWmi wifi_wmi;
static PeachTx wifi_tx;
static PeachRx wifi_rx;
static int wifi_rsn;
static struct { PeachMhiDma calibration; } wifi_wlfw;
static unsigned wifi_net_state, wifi_second_mode, wifi_second_up, restarts, second_dsts;
static unsigned pk_awdl_stage, pk_awdl_pass, pk_awdl_epoch;
unsigned peach_rx_ap_vdev, peach_htt_extra_vdevs;

static uint64_t wifi_now(void *c) { (void)c; return now += 50; }
static void wifi_sleep(void *c, unsigned us) { (void)c; now += us; }
static void wifi_barrier(void *c) { (void)c; }
static void peach_rsn_clear(int *r) { (void)r; }
static int net_status_error;
static void peach_net_status(const PeachWmi *w, unsigned state, int error) { (void)w; (void)state; net_status_error = error; }
static int wifi_second_all(void) { wifi_second_up = 1; return 0; }
static PeachSrng second_ring;
static int wifi_second_dst(void) { wifi_rx.second = &second_ring; second_dsts++; return 0; }

static int
wifi_allocate_dma(void *c, size_t bytes, PeachMhiDma *out)
{
	static uint64_t next = 0x10000000;

	(void)c;
	*out = (PeachMhiDma){ calloc(1, bytes), next, bytes };
	next += (bytes + 0xffff) & ~0xffffull;
	return 0;
}

void peach_rx_queue_descriptor(void *d, unsigned tid, unsigned window, int ssn) { (void)window; (void)ssn; *(uint8_t *)d = (uint8_t)(tid + 1); }

/* ---- what the rest of the system is told ---- */

static int said_running, said_error, states, arrived, left;
static unsigned said_count, inputs;
void board_hotspot_state(int running, int error) { CHECK(lock_depth == 0); said_running = running; said_error = error; states++; }
void board_hotspot_client(const uint8_t mac[6], int here, unsigned count) { (void)mac; CHECK(lock_depth == 0); arrived += here; left += !here; said_count = count; }
void board_hotspot_input(const void *packet, size_t length) { (void)packet; (void)length; CHECK(lock_depth == 0); inputs++; }

/* ---- the firmware ---- */

static struct { uint32_t id; unsigned bytes; uint8_t p[2100]; } sent[256];
static unsigned sent_n;
static struct { unsigned bytes; uint8_t p[700]; } events[32];
static unsigned events_put, events_get;
static PeachHttPeer peers[8];
static unsigned start_status, created[4];
static uint8_t to_client[8][600];               /* EAPOL */
static size_t to_client_length[8];
static unsigned to_client_n, mgmt_n;
static uint8_t mgmt[8][512];
static struct { unsigned peer, bytes; uint8_t p[64]; } data[64];
static unsigned data_n, ring_room = 1000, mute;

static void
event(uint32_t id, unsigned tag, const void *body, unsigned length)
{
	uint8_t *p = events[events_put % 32].p;

	p32(p, id);
	p32(p + 4, tag << 16 | length);
	memcpy(p + 8, body, length);
	events[events_put++ % 32].bytes = 8 + length;
}

const PeachHttPeer *
peach_htt_peer(const PeachHtt *t, unsigned vdev, const unsigned char mac[6])
{
	(void)t;
	for (unsigned i = 0; i < 8; i++) {
		if (peers[i].mapped && peers[i].vdev == vdev && memcmp(peers[i].mac, mac, 6) == 0) {
			return &peers[i];
		}
	}
	return NULL;
}
int peach_htt_setup_ring(PeachHtt *t, const PeachHttRing *r) { (void)t; (void)r; abort(); }

int
peach_htc_send(PeachHtc *t, unsigned service_id, const void *packet, size_t n)
{
	const uint8_t *p = packet, *q;
	uint32_t id = u32(p);
	uint8_t body[36] = { 0 };

	(void)t;
	CHECK(service_id == 0x100 && n <= sizeof(sent[0].p) && n % 4 == 0 && lock_depth == 0);
	for (q = p + 4; q + 4 <= p + n; q += 4 + (u32(q) & 0xffff)) {
	}
	CHECK(q == p + n);                      /* the TLVs fill the command to the byte */
	sent[sent_n % 256].id = id;
	sent[sent_n % 256].bytes = (unsigned)n;
	memcpy(sent[sent_n++ % 256].p, p, n);
	switch (id) {
	case 0x5001:
		CHECK(!created[u32(p + 8)]);
		created[u32(p + 8)] = 1;
		break;
	case 0x5003:                            /* vdev start: status and MAC */
		CHECK(created[u32(p + 8)] && peach_htt_peer(NULL, u32(p + 8), ap) != NULL);
		p32(body, u32(p + 8)); p32(body + 12, start_status); p32(body + 24, wifi_second_mode ? 2 : 1);
		event(0x5001, TAG_STARTED, body, 36);
		break;
	case 0x5006:
		p32(body, u32(p + 8));
		event(0x5002, 0, body, 4);
		break;
	case 0x5009:
		CHECK(peach_htt_peer(NULL, u32(p + 8), p + 12) != NULL);
		p32(body, u32(p + 8)); memcpy(body + 4, p + 12, 8); p32(body + 12, u32(p + 20)); p32(body + 16, u32(p + 24));
		event(0x5003, TAG_KEY_DONE, body, 24);
		break;
	case 0x6001:
		CHECK(peach_htt_peer(NULL, u32(p + 8), p + 12) == NULL);
		for (unsigned i = 0; i < 8; i++) {
			if (!peers[i].mapped) {
				peers[i].mapped = peers[i].ast_valid = peers[i].hash_valid = 1;
				peers[i].vdev = u32(p + 8);
				peers[i].peer = 40 + i;
				memcpy(peers[i].mac, p + 12, 6);
				break;
			}
		}
		break;
	case 0x6002:
		CHECK(peach_htt_peer(NULL, u32(p + 8), p + 12) != NULL);
		for (unsigned i = 0; i < 8; i++) {
			if (peers[i].mapped && memcmp(peers[i].mac, p + 12, 6) == 0) {
				peers[i].mapped = 0;
			}
		}
		p32(body, u32(p + 8)); memcpy(body + 4, p + 12, 8);
		event(0x6007, 0, body, 12);
		break;
	case 0x6005:
		CHECK(peach_htt_peer(NULL, u32(p + 16), p + 8) != NULL);
		p32(body, u32(p + 16)); memcpy(body + 4, p + 8, 8);
		event(0x6006, TAG_ASSOC_CONF, body, 16);
		break;
	case 0x7008:                            /* a management frame: at most 64 bytes of it in the command, the rest in memory */
		CHECK(u32(p + 8) == 3 && u32(p + 28) >= 24);
		{
			unsigned k = u32(p + 12) & 31;

			memcpy(mgmt[mgmt_n++ % 8], (uint8_t *)wifi_wmi.extra_dma.bytes + k * PEACH_WMI_MGMT_TX_BYTES, 512);
			p32(body, u32(p + 12));
			if (mute == 0) {
				event(0x7006, TAG_MGMT_DONE, body, 12);
			}
		}
		break;
	}
	return 0;
}

int
peach_htc_poll(PeachHtc *t)
{
	(void)t;
	while (events_get != events_put) {
		unsigned k = events_get++ % 32;

		peach_wmi_receive(&wifi_wmi, events[k].p, events[k].bytes);
	}
	return 0;
}

int
peach_tx_client(PeachTx *t, const PeachHttPeer *peer, unsigned lmac, unsigned pdev, const void *packet, size_t bytes, unsigned tid,
    unsigned notify)
{
	(void)t; (void)tid;
	CHECK(peer->mapped && peer->vdev == 3 && memcmp(packet, peer->mac, 6) == 0 && lock_depth == 0);
	CHECK(lmac == (wifi_second_mode ? 1u : 0u) && pdev == (wifi_second_mode ? 2u : 1u));
	if (notify) {
		memcpy(to_client[to_client_n % 8], packet, bytes);
		to_client_length[to_client_n++ % 8] = bytes;
		return 0;
	}
	if (ring_room == 0) {
		return PeachCeFull;
	}
	ring_room--;
	data[data_n % 64].peer = peer->peer;
	data[data_n % 64].bytes = (unsigned)bytes;
	memcpy(data[data_n++ % 64].p, packet, bytes < 64 ? bytes : 64);
	return 0;
}

static void
wifi_boot(void)
{
	static const unsigned channels[][2] = { { 2412, 0 }, { 2437, 0 }, { 5180, 0 }, { 5260, 8 }, { 5745, 0 } };
	const PeachHtcOps ops = { .now_us = wifi_now, .sleep_us = wifi_sleep };

	memset(&wifi_wmi, 0, sizeof(wifi_wmi));
	memset(&wifi_tx, 0, sizeof(wifi_tx));
	memset(&wifi_rx, 0, sizeof(wifi_rx));
	memset(peers, 0, sizeof(peers));
	memset(created, 0, sizeof(created));
	events_get = events_put = 0;
	wifi_second_up = 0;
	wifi_htc.ops = ops;
	wifi_wmi.htc = &wifi_htc;
	wifi_wmi.ops.barrier = wifi_barrier;
	wifi_wmi.ops.allocate = wifi_allocate_dma;
	wifi_wmi.ops.iova_base = 0x10000000;
	wifi_wmi.ops.iova_bytes = 0x70000000;
	wifi_wmi.ready = wifi_wmi.vdev_sent = wifi_wmi.radio.valid = 1;
	wifi_wmi.radio.pdev = 1;
	wifi_wmi.radio.bands = 3;
	wifi_wmi.regulatory[0].valid = 1;
	wifi_wmi.radio.tx_chains = wifi_wmi.radio.rx_chains = 3;
	wifi_wmi.dual_valid = wifi_second_mode;
	wifi_wmi.dual_pdev = 2;
	wifi_wmi.dual_lmac = 1;
	memcpy(wifi_wmi.mac, "\x00\x0a\x0b\x0c\x0d\x0f", 6);
	add_service(&wifi_wmi, 79);
	add_service(&wifi_wmi, 92);
	for (unsigned i = 0; i < 5; i++) {
		wifi_wmi.channels[i].frequency = channels[i][0];
		wifi_wmi.channels[i].flags = channels[i][1];
		wifi_wmi.channel_count++;
	}
}

static int
wifi_restart_mission(PeachMhiDma calibration)
{
	(void)calibration;
	restarts++;
	pk_awdl_epoch++;
	wifi_boot();
	return 0;
}

#include "../drivers/board/pk_hotspot.h"

/* ---- the world around it ---- */

static void
beats(unsigned n)
{
	while (n-- != 0) {
		CHECK(peach_htc_poll(&wifi_htc) == 0);
		CHECK(wifi_hotspot() == 0);
		CHECK(wifi_wmi.error == 0);
		now += 5000;
	}
}

/* the last command of a kind, or NULL */
static const uint8_t *
command(uint32_t id, unsigned *count)
{
	const uint8_t *last = NULL;
	unsigned n = 0;

	for (unsigned i = sent_n > 256 ? sent_n - 256 : 0; i < sent_n; i++) {
		if (sent[i % 256].id == id) {
			last = sent[i % 256].p;
			n++;
		}
	}
	if (count != NULL) {
		*count = n;
	}
	return last;
}

/* a management frame heard on the air */
static void
heard(const uint8_t *frame, size_t length, unsigned frequency)
{
	uint8_t b[700] = { 0 };
	unsigned padded = (unsigned)(length + 3) & ~3u;

	p32(b + 16, (uint32_t)length);
	p32(b + 60, wifi_second_mode ? 2 : 1);
	p32(b + 64, frequency);
	p32(b + 68, 17u << 16 | padded);
	memcpy(b + 72, frame, length);
	event(0x7001, TAG_MGMT, b, 72 + padded);
	p32(events[(events_put - 1) % 32].p + 4, TAG_MGMT << 16 | 68);
}

static struct hotspot_config
wanted(unsigned frequency, bool secured)
{
	struct hotspot_config c = { .ssid = "Phone", .ssid_length = 5, .secured = secured, .ht = true, .frequency = (uint16_t)frequency,
		                    .most = HOTSPOT_CLIENTS };

	memcpy(c.mac, ap, 6);
	memset(c.pmk, 0x42, 32);
	return c;
}

static void
from_client(const uint8_t *packet, size_t length, const uint8_t mac[6], bool encrypted, uint64_t pn)
{
	const PeachHttPeer *peer = peach_htt_peer(NULL, 3, mac);
	PeachRxInfo info = { .vdev = 3, .peer = peer != NULL ? peer->peer : 0, .encrypted = encrypted, .pn = pn };

	wifi_hotspot_receive(packet, length, &info);
}

static void
join_phone(const uint8_t mac[6], unsigned frequency, uint8_t ptk[60])
{
	uint8_t f[256], snonce[32], p[256];
	size_t n;
	uint8_t *m;

	n = client_header(f, FRAME_AUTH, mac);
	memset(f + n, 0, 6);
	f[n + 2] = 1;
	heard(f, n + 6, frequency);
	beats(1);
	CHECK(mgmt[(mgmt_n - 1) % 8][0] == FRAME_AUTH && memcmp(mgmt[(mgmt_n - 1) % 8] + 4, mac, 6) == 0);
	heard(f, assoc_frame(f, mac, client_rsn, sizeof(client_rsn), "Phone"), frequency);
	beats(1);
	CHECK(mgmt[(mgmt_n - 1) % 8][0] == FRAME_ASSOC_ANSWER && le16(mgmt[(mgmt_n - 1) % 8] + 26) == 0);
	beats(10);
	m = to_client[(to_client_n - 1) % 8];
	memset(snonce, mac[5], 32);
	client_ptk(mac, 0x42, m + 31, snonce, ptk);
	n = client_message(p, mac, 0x010a, be64(m + 23), snonce, client_rsn, sizeof(client_rsn), ptk);
	from_client(p, n, mac, false, 0);
	beats(1);
	m = to_client[(to_client_n - 1) % 8];
	CHECK(be16(m + 19) == 0x13ca);
	n = client_message(p, mac, 0x030a, be64(m + 23), NULL, NULL, 0, ptk);
	from_client(p, n, mac, false, 0);
	beats(1);
	n = 0;
	CHECK(memcmp(command(0x5009, NULL) + 12, mac, 6) == 0 && memcmp(command(0x5009, NULL) + 112, ptk + 32, 16) == 0);
	CHECK(memcmp(command(0x6004, NULL) + 12, mac, 6) == 0 && u32(command(0x6004, NULL) + 8) == 3 &&
	    u32(command(0x6004, NULL) + 20) == 3 && u32(command(0x6004, NULL) + 24) == 1);
}

static void
ether(uint8_t *p, const uint8_t *to, const uint8_t *from)
{
	memset(p, 0, 100);
	memcpy(p, to, 6);
	memcpy(p + 6, from, 6);
	p[12] = 8;
}

static void
whole(unsigned second)
{
	static const uint8_t all[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, host[6] = { 2, 9, 9, 9, 9, 9 };
	struct hotspot_config c = wanted(5180, true);
	uint8_t ptk[60], p[100];
	const uint8_t *k;
	unsigned n, before;

	wifi_second_mode = second;
	wifi_boot();
	sent_n = restarts = arrived = left = states = inputs = data_n = second_dsts = 0;

	/* wifid says "off" as it starts; then on. The station is in a network: the firmware is started afresh, once */
	CHECK(pk_hotspot_ask(NULL) == 0);
	beats(2);
	CHECK(states == 0 && !wifi_hotspot_holds());
	wifi_tx.bound = wifi_wmi.vdev_start_sent = wifi_wmi.vdev_started = 1;
	CHECK(pk_hotspot_ask(&c) == 0 && wifi_hotspot_holds());
	CHECK(pk_hotspot_send(p, 60) == ENETDOWN);
	beats(1);
	CHECK(restarts == 1 && net_status_error == ENETDOWN && said_running && states == 1 && peach_rx_ap_vdev == 3);
	CHECK(second_dsts == second);
	k = command(0x5001, &n);
	CHECK(n == 1 && u32(k + 8) == 3 && u32(k + 12) == 1 && memcmp(k + 20, ap, 6) == 0);
	k = command(0x5003, NULL);
	CHECK(u32(k + 28) == 5 && memcmp(k + 32, "Phone", 5) == 0 && u32(k + 148) == 5180);
	k = command(0x7003, NULL);              /* the beacon: a whole frame, its TIM where it is said to be */
	CHECK(u32(k + 8) == 3 && k[68 + 8 + 0] == 0x80 && k[76 + u32(k + 12)] == 5);
	CHECK(command(0x5005, NULL) != NULL);
	k = command(0x5009, NULL);              /* the group key, on its own peer */
	CHECK(memcmp(k + 12, ap, 6) == 0 && u32(k + 20) == 1 && u32(k + 24) == 1);

	join_phone(anna, 5180, ptk);
	CHECK(arrived == 1 && said_count == 1 && pk_hotspot.clients[0].phase == HOTSPOT_READY);
	(void)command(0x6013, &n);
	CHECK(n == 9);                          /* TIDs 0 to 7 and 16 */
	k = command(0x6005, NULL);
	CHECK(u32(k + 24) == 1 && (u32(k + 28) & 0x1016) == 0x1016);

	/* its packets go in, once each and only under its key; not another's under its address */
	ether(p, ap, anna);
	from_client(p, 60, anna, true, 1);
	from_client(p, 60, anna, true, 1);
	from_client(p, 60, anna, false, 2);
	CHECK(inputs == 1);
	ether(p, ap, bob);
	from_client(p, 60, anna, true, 3);
	CHECK(inputs == 1);

	join_phone(bob, 5180, ptk);
	CHECK(arrived == 2 && said_count == 2);
	/* a packet from one client's radio under the other's address */
	{
		PeachRxInfo info = { .vdev = 3, .peer = peach_htt_peer(NULL, 3, bob)->peer, .encrypted = 1, .pn = 50 };

		ether(p, ap, anna);
		wifi_hotspot_receive(p, 60, &info);
		CHECK(inputs == 1);
	}

	/* out: to one, to everybody (each a copy addressed to it), to nobody we know */
	before = data_n;
	ether(p, bob, host);
	CHECK(pk_hotspot_send(p, 60) == 0);
	ether(p, all, host);
	CHECK(pk_hotspot_send(p, 60) == 0);
	ether(p, host, ap);
	CHECK(pk_hotspot_send(p, 60) == 0);
	beats(1);
	CHECK(data_n == before + 3 && memcmp(data[before].p, bob, 6) == 0 && memcmp(data[before + 1].p, anna, 6) == 0 &&
	    memcmp(data[before + 2].p, bob, 6) == 0 && pk_hotspot_tx_unknown == 1);

	/* the ring full in the middle of a broadcast, and before its first copy: nobody is left out, nobody has it twice */
	for (unsigned room = 0; room < 2; room++) {
		before = data_n;
		ring_room = room;
		ether(p, all, host);
		CHECK(pk_hotspot_send(p, 60) == 0);
		beats(3);
		CHECK(data_n == before + room);
		ring_room = 1000;
		beats(1);
		CHECK(data_n == before + 2 && memcmp(data[before].p, anna, 6) == 0 && memcmp(data[before + 1].p, bob, 6) == 0);
	}

	/* from one client to the other: straight there, not into the system; a broadcast of a client is not sent back to it */
	before = data_n;
	n = inputs;
	ether(p, bob, anna);
	from_client(p, 60, anna, true, 10);
	beats(1);
	CHECK(inputs == n && data_n == before + 1 && memcmp(data[before].p, bob, 6) == 0);
	ether(p, all, anna);
	from_client(p, 60, anna, true, 11);
	CHECK(inputs == n + 1);

	/* the firmware gives one up */
	{
		uint8_t b[12] = { 0 };

		memcpy(b, bob, 6);
		event(0x6001, 0, b, 12);
		beats(2);
		CHECK(left == 1 && said_count == 1 && hotspot_find(&pk_hotspot, bob) == NULL && peach_htt_peer(NULL, 3, bob) == NULL);
	}

	/* the firmware restarts under it: up again with a vdev of its own, and the client comes back */
	CHECK(wifi_restart_mission(wifi_wlfw.calibration) == 0);
	states = 0;
	beats(1);
	CHECK(left == 2 && said_running && states == 2 && pk_hotspot.clients[0].phase == HOTSPOT_FREE);
	join_phone(anna, 5180, ptk);
	CHECK(arrived == 3);

	/* off: the client is told and its peer gone; then on once more without a new vdev, on another channel, open */
	CHECK(pk_hotspot_ask(NULL) == 0);
	beats(1);
	CHECK(!said_running && left == 3 && peach_htt_peer(NULL, 3, anna) == NULL && !wifi_hotspot_holds() && peach_rx_ap_vdev == 0);
	CHECK(u32(command(0x5006, NULL) + 8) == 3);
	CHECK(pk_hotspot_send(p, 60) == ENETDOWN);
	(void)command(0x5001, &before);
	c = wanted(5260, false);                /* (a radar channel: another is taken) */
	CHECK(pk_hotspot_ask(&c) == 0);
	beats(1);
	(void)command(0x5001, &n);
	CHECK(said_running && n == before && wifi_wmi.ap.frequency == 2437);
	CHECK(pk_hotspot_ask(NULL) == 0);
	beats(1);
	CHECK(!said_running);
}

static void
refused(void)
{
	struct hotspot_config c = wanted(2437, true);

	/* the firmware does not start it: said, and the radio is free again */
	wifi_second_mode = 0;
	wifi_boot();
	start_status = 5;
	states = 0;
	CHECK(pk_hotspot_ask(&c) == 0);
	beats(3);
	CHECK(states == 1 && !said_running && said_error != 0 && !wifi_hotspot_holds());
	start_status = 0;
	CHECK(pk_hotspot_ask(&c) == 0);
	beats(1);
	CHECK(said_running);
	/* a firmware that dies under it again and again: not for ever */
	for (unsigned i = 0; i < 5; i++) {
		(void)wifi_restart_mission(wifi_wlfw.calibration);
		beats(2);
	}
	CHECK(!said_running && said_error != 0 && !wifi_hotspot_holds());
}

/* management frames the firmware never answers for: their places are not lost for ever */
static void
unanswered(void)
{
	struct hotspot_config c = wanted(2437, true);
	uint8_t f[40], ptk[60];
	unsigned n;

	wifi_boot();
	CHECK(pk_hotspot_ask(&c) == 0);
	beats(1);
	mute = 1;
	for (unsigned i = 0; i < 20; i++) {
		(void)client_header(f, FRAME_PROBE, anna);
		memcpy(f + 24, "\x00\x00\x01\x01\x02", 5);
		heard(f, 29, 2437);
		beats(1);
	}
	mute = 0;
	n = mgmt_n;
	heard(f, 29, 2437);
	beats(1);
	CHECK(mgmt_n == n && pk_hotspot_air_full >= 4);
	now += 6000000;
	beats(1);
	join_phone(anna, 2437, ptk);
	CHECK(pk_hotspot_ask(NULL) == 0);
	beats(3);
	CHECK(!said_running && pk_hotspot_slots == 0);
}

/* the same clients again and again: the queues' storage goes round, and one that rests is not written */
static void
coming_and_going(void)
{
	struct hotspot_config c = wanted(2437, true);
	uint8_t ptk[60], f[40];
	unsigned used = 0;

	wifi_boot();
	CHECK(pk_hotspot_ask(&c) == 0);
	beats(1);
	for (unsigned i = 0; i < 150; i++) {
		join_phone(anna, 2437, ptk);
		(void)client_header(f, FRAME_DEAUTH, anna);
		f[24] = 3;
		f[25] = 0;
		heard(f, 26, 2437);
		beats(1);
		CHECK(hotspot_ready_count(&pk_hotspot) == 0);
		now += 2000000;
	}
	for (unsigned i = 0; i < PK_HOTSPOT_QUEUES; i++) {
		used += pk_hotspot_queue[i].used;
	}
	CHECK(used == 0);
	CHECK(pk_hotspot_ask(NULL) == 0);
	beats(1);
}

int
main(int argc, char **argv)
{
	chatty = argc > 1 && strcmp(argv[1], "-v") == 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	aes_tables();
	peach_wmi_vdevs = 4;
	CHECK(pk_hotspot_ask(NULL) == ENXIO);   /* without the boot-arg */
	boot_arg = 0;
	wifi_hotspot_init();
	CHECK(peach_wmi_ap_wanted == 0 && pk_hotspot_q == NULL);
	boot_arg = 1;
	wifi_hotspot_init();
	CHECK(peach_wmi_ap_wanted == 1 && pk_hotspot_q != NULL && wifi_hotspot_beat() == 0);
	whole(0);
	whole(1);
	refused();
	unanswered();
	coming_and_going();
	printf("hotspot_radio_test: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
