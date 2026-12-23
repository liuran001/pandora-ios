/*
 * The access point of Personal Hotspot, without the radio (hotspot_core.h).
 */
#if defined(KERNEL)
#include <libkern/libkern.h>
#include <string.h>
#else
#include <string.h>
#endif
#include "hotspot_core.h"

#define MILLISECOND     1000ull
#define SECOND          1000000ull

/* 802.11 frame control, the first byte */
#define FRAME_ASSOC             0x00u
#define FRAME_ASSOC_ANSWER      0x10u
#define FRAME_REASSOC           0x20u
#define FRAME_REASSOC_ANSWER    0x30u
#define FRAME_PROBE             0x40u
#define FRAME_PROBE_ANSWER      0x50u
#define FRAME_BEACON            0x80u
#define FRAME_DISASSOC          0xa0u
#define FRAME_AUTH              0xb0u
#define FRAME_DEAUTH            0xc0u
#define FRAME_ACTION            0xd0u

/* EAPOL-Key's information field */
#define KEY_VERSION     0x0002u         /* HMAC-SHA1 and AES key wrap */
#define KEY_PAIRWISE    0x0008u
#define KEY_INSTALL     0x0040u
#define KEY_ACK         0x0080u
#define KEY_MIC         0x0100u
#define KEY_SECURE      0x0200u
#define KEY_ERROR       0x0400u
#define KEY_REQUEST     0x0800u
#define KEY_ENCRYPTED   0x1000u
#define KEY_FIXED       95u             /* the descriptor, up to its data */

static const uint8_t everybody[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t our_rsn[] = { 48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 };
static const uint8_t rates_2g[] = { 0x82, 0x84, 0x8b, 0x96, 12, 18, 24, 36, 48, 72, 96, 108 };
static const uint8_t rates_5g[] = { 0x8c, 18, 0x98, 36, 0xb0, 72, 96, 108 };

static void
wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;

	while (n--) {
		*v++ = 0;
	}
}

static bool
same(const uint8_t *a, const uint8_t *b, size_t n)
{
	uint8_t v = 0;

	while (n--) {
		v |= *a++ ^ *b++;
	}
	return v == 0;
}

static unsigned
le16(const uint8_t *p)
{
	return p[0] | (unsigned)p[1] << 8;
}

static unsigned
be16(const uint8_t *p)
{
	return (unsigned)p[0] << 8 | p[1];
}

static void
put_le16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void
put_be16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static uint64_t
be64(const uint8_t *p)
{
	uint64_t v = 0;

	for (unsigned i = 0; i < 8; i++) {
		v = v << 8 | p[i];
	}
	return v;
}

static void
put_be64(uint8_t *p, uint64_t v)
{
	for (unsigned i = 0; i < 8; i++) {
		p[7 - i] = (uint8_t)(v >> (8 * i));
	}
}

static void
say(struct hotspot *h, const char *what, const struct hotspot_client *client, unsigned value)
{
	if (h->ops.say != NULL) {
		h->ops.say(h->ops.context, what, client, value);
	}
}

bool
hotspot_channel(uint16_t frequency, uint8_t *channel)
{
	unsigned n = frequency == 2484 ? 14 : frequency >= 2412 && frequency <= 2472 && (frequency - 2407) % 5 == 0 ?
	    (frequency - 2407u) / 5 : frequency >= 5180 && frequency <= 5885 && frequency % 5 == 0 ? (frequency - 5000u) / 5 : 0;

	if (channel != NULL) {
		*channel = (uint8_t)n;
	}
	return n != 0;
}

const uint8_t *
hotspot_element(const uint8_t *elements, size_t length, uint8_t id, size_t least)
{
	for (size_t at = 0; at + 2 <= length && at + 2 + elements[at + 1] <= length; at += 2u + elements[at + 1]) {
		if (elements[at] == id && 2u + elements[at + 1] >= least) {
			return elements + at;
		}
	}
	return NULL;
}

/* WMM's element: what a client says (subtype 0) or the parameters (1) */
static const uint8_t *
wmm_element(const uint8_t *elements, size_t length)
{
	for (size_t at = 0; at + 2 <= length && at + 2 + elements[at + 1] <= length; at += 2u + elements[at + 1]) {
		if (elements[at] == 221 && elements[at + 1] >= 7 && memcmp(elements + at + 2, "\x00\x50\xf2\x02", 4) == 0) {
			return elements + at;
		}
	}
	return NULL;
}

/* ---- the frames -------------------------------------------------------------------------------------- */

static size_t
header(const struct hotspot *h, uint8_t *out, uint8_t type, const uint8_t to[6])
{
	memset(out, 0, 24);
	out[0] = type;
	memcpy(out + 4, to, 6);
	memcpy(out + 10, h->config.mac, 6);
	memcpy(out + 16, h->config.mac, 6);
	return 24;                      /* (the firmware numbers it) */
}

static unsigned
our_capabilities(const struct hotspot *h)
{
	return 0x0001u | (h->config.secured ? 0x0010u : 0) | (h->config.frequency < 3000 ? 0x0420u : 0);  /* ESS, privacy, short */
}

static size_t
put_rates(const struct hotspot *h, uint8_t *out, bool extended)
{
	const uint8_t *all = h->config.frequency < 3000 ? rates_2g : rates_5g;
	const size_t count = h->config.frequency < 3000 ? sizeof(rates_2g) : sizeof(rates_5g);
	const size_t from = extended ? 8 : 0, n = extended ? count - 8 : 8;

	if (n == 0) {
		return 0;
	}
	out[0] = extended ? 50 : 1;
	out[1] = (uint8_t)n;
	memcpy(out + 2, all + from, n);
	return 2 + n;
}

static size_t
put_ht(const struct hotspot *h, uint8_t *out)
{
	uint8_t channel = 0;

	(void)hotspot_channel(h->config.frequency, &channel);
	memset(out, 0, 28 + 24);
	out[0] = 45;
	out[1] = 26;
	put_le16(out + 2, 0x002c);      /* no SM power save, short guard interval at 20 MHz */
	out[4] = 0x17;                  /* A-MPDU up to 64 KB, 4 us apart */
	out[5] = 0xff;
	out[6] = h->config.streams >= 2 ? 0xff : 0;
	out[28] = 61;
	out[29] = 22;
	out[30] = channel;
	return 28 + 24;
}

static size_t
put_wmm(uint8_t *out)
{
	static const uint8_t wmm[] = { 221, 24, 0x00, 0x50, 0xf2, 2, 1, 1, 0, 0, 0x03, 0xa4, 0, 0, 0x27, 0xa4, 0, 0,
		0x42, 0x43, 0x5e, 0, 0x62, 0x32, 0x2f, 0 };

	memcpy(out, wmm, sizeof(wmm));
	return sizeof(wmm);
}

size_t
hotspot_beacon(const struct hotspot *h, const uint8_t to[6], uint8_t *out, size_t room, unsigned *tim)
{
	const struct hotspot_config *c = &h->config;
	uint8_t channel = 0;
	size_t n;

	if (room < 256 || !hotspot_channel(c->frequency, &channel)) {
		return 0;
	}
	n = header(h, out, to != NULL ? FRAME_PROBE_ANSWER : FRAME_BEACON, to != NULL ? to : everybody);
	memset(out + n, 0, 8);          /* the time: the radio's */
	put_le16(out + n + 8, HOTSPOT_BEACON_TU);
	put_le16(out + n + 10, our_capabilities(h));
	n += 12;
	out[n++] = 0;
	out[n++] = c->hidden && to == NULL ? 0 : c->ssid_length;
	if (!c->hidden || to != NULL) {
		memcpy(out + n, c->ssid, c->ssid_length);
		n += c->ssid_length;
	}
	n += put_rates(h, out + n, false);
	if (c->frequency < 3000) {
		out[n++] = 3;
		out[n++] = 1;
		out[n++] = channel;
	}
	if (to == NULL) {
		if (tim != NULL) {
			*tim = (unsigned)n;
		}
		memcpy(out + n, "\x05\x04\x00\x01\x00\x00", 6);
		n += 6;
	}
	if (c->frequency < 3000) {
		out[n++] = 42;          /* ERP: nobody to protect from */
		out[n++] = 1;
		out[n++] = 0;
	}
	n += put_rates(h, out + n, true);
	if (c->secured) {
		memcpy(out + n, our_rsn, sizeof(our_rsn));
		n += sizeof(our_rsn);
	}
	if (c->ht) {
		n += put_ht(h, out + n);
	}
	n += put_wmm(out + n);
	return n;
}

static void
send_auth(struct hotspot *h, const uint8_t to[6], unsigned algorithm, unsigned status)
{
	uint8_t frame[30];

	(void)header(h, frame, FRAME_AUTH, to);
	put_le16(frame + 24, algorithm);
	put_le16(frame + 26, 2);
	put_le16(frame + 28, status);
	(void)h->ops.management(h->ops.context, frame, sizeof(frame));
}

static void
send_deauth(struct hotspot *h, const uint8_t to[6], unsigned reason)
{
	uint8_t frame[26];

	(void)header(h, frame, FRAME_DEAUTH, to);
	put_le16(frame + 24, reason);
	(void)h->ops.management(h->ops.context, frame, sizeof(frame));
}

static void
send_association(struct hotspot *h, const uint8_t to[6], bool again, unsigned status, const struct hotspot_client *client)
{
	uint8_t frame[HOTSPOT_FRAME_MOST];
	size_t n = header(h, frame, again ? FRAME_REASSOC_ANSWER : FRAME_ASSOC_ANSWER, to);

	put_le16(frame + n, our_capabilities(h));
	put_le16(frame + n + 2, status);
	put_le16(frame + n + 4, status == 0 ? 0xc000u | client->aid : 0);
	n += 6;
	n += put_rates(h, frame + n, false);
	n += put_rates(h, frame + n, true);
	if (status == 0 && client->ht) {
		n += put_ht(h, frame + n);
	}
	if (status == 0 && client->qos) {
		n += put_wmm(frame + n);
	}
	(void)h->ops.management(h->ops.context, frame, n);
}

/* ---- the clients ------------------------------------------------------------------------------------- */

struct hotspot_client *
hotspot_find(struct hotspot *h, const uint8_t mac[6])
{
	for (unsigned i = 0; i < HOTSPOT_CLIENTS; i++) {
		if (h->clients[i].phase != HOTSPOT_FREE && memcmp(h->clients[i].mac, mac, 6) == 0) {
			return &h->clients[i];
		}
	}
	return NULL;
}

unsigned
hotspot_ready_count(const struct hotspot *h)
{
	unsigned n = 0;

	for (unsigned i = 0; i < HOTSPOT_CLIENTS; i++) {
		n += h->clients[i].phase == HOTSPOT_READY;
	}
	return n;
}

/* its peer and keys away; the place stays the client's (KNOWN) or is free again */
static void
leave(struct hotspot *h, struct hotspot_client *client, bool forget)
{
	const enum hotspot_phase phase = client->phase;
	uint8_t mac[6];

	if (phase >= HOTSPOT_ASKED) {
		client->phase = HOTSPOT_KNOWN;
		h->ops.gone(h->ops.context, client, phase == HOTSPOT_READY);
	}
	memcpy(mac, client->mac, 6);
	wipe(client, sizeof(*client));
	if (!forget) {
		memcpy(client->mac, mac, 6);
		client->phase = HOTSPOT_KNOWN;
		client->last_sequence = 0xffff;
	}
}

static struct hotspot_client *
place(struct hotspot *h, const uint8_t mac[6])
{
	struct hotspot_client *client = hotspot_find(h, mac), *stale = NULL;

	if (client != NULL) {
		return client;
	}
	for (unsigned i = 0; i < h->config.most && i < HOTSPOT_CLIENTS; i++) {
		client = &h->clients[i];
		if (client->phase == HOTSPOT_FREE) {
			stale = client;
			break;
		}
		/* one that authenticated and never went on gives its place to the next */
		if (client->phase == HOTSPOT_KNOWN && (stale == NULL || client->since < stale->since)) {
			stale = client;
		}
	}
	if (stale != NULL) {
		wipe(stale, sizeof(*stale));
		memcpy(stale->mac, mac, 6);
		stale->phase = HOTSPOT_KNOWN;
		stale->last_sequence = 0xffff;
	}
	return stale;
}

/* ---- the WPA2 handshake ------------------------------------------------------------------------------ */

void
hotspot_wrap(const uint8_t kek[16], const uint8_t *plain, size_t length, uint8_t *out)
{
	const unsigned n = (unsigned)(length / 8);
	uint8_t block[16];

	memset(out, 0xa6, 8);
	memmove(out + 8, plain, length);
	for (unsigned j = 0; j < 6; j++) {
		for (unsigned i = 1; i <= n; i++) {
			memcpy(block, out, 8);
			memcpy(block + 8, out + 8 * i, 8);
			hotspot_aes128(kek, block, block);
			put_be64(out, be64(block) ^ (uint64_t)(n * j + i));
			memcpy(out + 8 * i, block + 8, 8);
		}
	}
	wipe(block, sizeof(block));
}

static void
derive(struct hotspot *h, const struct hotspot_client *client, const uint8_t snonce[32], uint8_t ptk[48])
{
	static const char label[] = "Pairwise key expansion";   /* (with its end: the zero the function wants) */
	uint8_t data[sizeof(label) + 76 + 1], out[20];
	const uint8_t *ours = h->config.mac, *theirs = client->mac;
	size_t n = sizeof(label);
	bool first = memcmp(ours, theirs, 6) < 0;

	memcpy(data, label, n);
	memcpy(data + n, first ? ours : theirs, 6);
	memcpy(data + n + 6, first ? theirs : ours, 6);
	n += 12;
	first = memcmp(client->anonce, snonce, 32) < 0;
	memcpy(data + n, first ? client->anonce : snonce, 32);
	memcpy(data + n + 32, first ? snonce : client->anonce, 32);
	n += 64;
	for (unsigned i = 0; i < 3; i++) {
		data[n] = (uint8_t)i;
		hotspot_hmac_sha1(h->config.pmk, 32, data, sizeof(data), out);
		memcpy(ptk + i * 20, out, i == 2 ? 8 : 20);
	}
	wipe(data, sizeof(data));
	wipe(out, sizeof(out));
}

/* message 1 or 3, with a counter of its own each time */
static void
send_key(struct hotspot *h, struct hotspot_client *client)
{
	const bool third = client->phase == HOTSPOT_KEYED;
	uint8_t packet[14 + 4 + KEY_FIXED + 80] = { 0 }, plain[72], mic[20];
	uint8_t *e = packet + 14, *key = e + 4;
	size_t data = 0;

	memcpy(packet, client->mac, 6);
	memcpy(packet + 6, h->config.mac, 6);
	put_be16(packet + 12, 0x888e);
	key[0] = 2;
	put_be16(key + 1, KEY_VERSION | KEY_PAIRWISE | KEY_ACK | (third ? KEY_INSTALL | KEY_MIC | KEY_SECURE | KEY_ENCRYPTED : 0));
	put_be16(key + 3, 16);
	put_be64(key + 5, ++client->replay);
	if (client->tries == 0) {
		client->first_replay = client->replay;
	}
	memcpy(key + 13, client->anonce, 32);
	if (third) {
		/* our RSN element as in the beacon, the group key (index 1), and the padding the key wrap needs */
		size_t n = sizeof(our_rsn);

		memcpy(plain, our_rsn, n);
		memcpy(plain + n, "\xdd\x16\x00\x0f\xac\x01\x01\x00", 8);
		memcpy(plain + n + 8, h->gtk, 16);
		n += 24;
		plain[n++] = 0xdd;
		while (n % 8 != 0) {
			plain[n++] = 0;
		}
		hotspot_wrap(client->ptk + 16, plain, n, key + KEY_FIXED);
		data = n + 8;
		wipe(plain, sizeof(plain));
	}
	put_be16(key + 93, (unsigned)data);
	e[0] = 2;
	e[1] = 3;
	put_be16(e + 2, (unsigned)(KEY_FIXED + data));
	if (third) {
		hotspot_hmac_sha1(client->ptk, 16, e, 4 + KEY_FIXED + data, mic);
		memcpy(key + 77, mic, 16);
	}
	client->tries++;
	(void)h->ops.eapol(h->ops.context, client, packet, 14 + 4 + KEY_FIXED + data);
}

static void
ready(struct hotspot *h, struct hotspot_client *client, const uint8_t *key, uint64_t now)
{
	int error = h->ops.open(h->ops.context, client, key);

	if (error != 0) {
		say(h, "its key was not taken", client, (unsigned)error);
		send_deauth(h, client->mac, 1);
		leave(h, client, true);
		return;
	}
	client->phase = HOTSPOT_READY;
	client->since = now;
	client->due = 0;
	say(h, "connected", client, hotspot_ready_count(h));
}

void
hotspot_eapol(struct hotspot *h, const uint8_t *packet, size_t length, uint64_t now)
{
	struct hotspot_client *client;
	const uint8_t *e = packet + 14, *key = e + 4;
	uint8_t copy[4 + KEY_FIXED + 256], mic[20], ptk[48];
	unsigned info;
	size_t body, data;
	uint64_t replay;

	if (length < 14 + 4 + KEY_FIXED || memcmp(packet, h->config.mac, 6) != 0 || be16(packet + 12) != 0x888e || e[1] != 3 ||
	    (client = hotspot_find(h, packet + 6)) == NULL) {
		return;
	}
	body = be16(e + 2);
	if (body < KEY_FIXED || body > length - 18 || 4 + body > sizeof(copy) || (data = be16(key + 93)) > body - KEY_FIXED ||
	    key[0] != 2) {
		return;
	}
	info = be16(key + 1);
	replay = be64(key + 5);
	if ((client->phase != HOTSPOT_ASKED && client->phase != HOTSPOT_KEYED) || (info & 7) != KEY_VERSION ||
	    (info & (KEY_PAIRWISE | KEY_MIC | KEY_ACK | KEY_ERROR | KEY_REQUEST)) != (KEY_PAIRWISE | KEY_MIC)) {
		return;                 /* (no group handshakes, and no new keys at a client's request) */
	}
	/* an answer to any of the messages of this kind sent so far: the first may arrive after the second was sent */
	if (replay < client->first_replay || replay > client->replay) {
		h->replayed++;
		return;
	}
	memcpy(copy, e, 4 + body);
	memset(copy + 4 + 77, 0, 16);
	if (client->phase == HOTSPOT_ASKED) {
		derive(h, client, key + 13, ptk);
	} else {
		memcpy(ptk, client->ptk, sizeof(ptk));
	}
	hotspot_hmac_sha1(ptk, 16, copy, 4 + body, mic);
	if (!same(mic, key + 77, 16)) {
		if (h->bad_mic++ < 8) {
			say(h, "its message is signed with another key: a wrong password", client, client->phase == HOTSPOT_ASKED ? 2 : 4);
		}
		wipe(ptk, sizeof(ptk));
		return;
	}
	if (client->phase == HOTSPOT_ASKED) {
		/* what it associated with is what it says under the key: nobody talked it into less */
		if (data != client->rsn_length || memcmp(key + KEY_FIXED, client->rsn, data) != 0) {
			say(h, "message 2 names other security than its association", client, (unsigned)data);
			send_deauth(h, client->mac, 17);
			leave(h, client, true);
		} else {
			memcpy(client->ptk, ptk, sizeof(ptk));
			client->phase = HOTSPOT_KEYED;
			client->tries = 0;
			client->due = now + 250 * MILLISECOND;
			send_key(h, client);
		}
	} else if (data == 0) {
		ready(h, client, client->ptk + 32, now);
	}
	wipe(ptk, sizeof(ptk));
}

/* ---- what comes in ----------------------------------------------------------------------------------- */

static void
probe(struct hotspot *h, const uint8_t *frame, size_t length)
{
	const uint8_t *ssid = hotspot_element(frame + 24, length - 24, 0, 2);
	uint8_t answer[HOTSPOT_FRAME_MOST];
	size_t n;

	if (ssid == NULL || (memcmp(frame + 16, everybody, 6) != 0 && memcmp(frame + 16, h->config.mac, 6) != 0)) {
		return;
	}
	if (ssid[1] == 0 ? h->config.hidden :
	    ssid[1] != h->config.ssid_length || memcmp(ssid + 2, h->config.ssid, ssid[1]) != 0) {
		return;
	}
	n = hotspot_beacon(h, frame + 10, answer, sizeof(answer), NULL);
	if (n != 0) {
		(void)h->ops.management(h->ops.context, answer, n);
	}
}

/* 0, or the status code to refuse with: only WPA2-PSK with CCMP for all */
static unsigned
judge_rsn(const uint8_t *rsn)
{
	const size_t end = 2u + rsn[1];
	size_t at = 8;
	unsigned count;
	bool found = false;

	if (end < 8 || end > sizeof(((struct hotspot_client *)0)->rsn) || le16(rsn + 2) != 1) {
		return 40;
	}
	if (memcmp(rsn + 4, "\x00\x0f\xac\x04", 4) != 0) {
		return 41;
	}
	for (unsigned list = 0; list < 2; list++) {             /* the pairwise ciphers, then the ways to authenticate */
		if (at + 2 > end || (count = le16(rsn + at)) != 1 || at + 6 > end) {
			return list == 0 ? 42 : 43;
		}
		found = memcmp(rsn + at + 2, list == 0 ? "\x00\x0f\xac\x04" : "\x00\x0f\xac\x02", 4) == 0;
		if (!found) {
			return list == 0 ? 42 : 43;
		}
		at += 6;
	}
	return 0;
}

static void
meet_rates(const struct hotspot *h, struct hotspot_client *client, const uint8_t *elements, size_t length)
{
	const uint8_t *ours = h->config.frequency < 3000 ? rates_2g : rates_5g;
	const unsigned count = h->config.frequency < 3000 ? sizeof(rates_2g) : sizeof(rates_5g);
	const uint8_t *lists[2] = { hotspot_element(elements, length, 1, 3), hotspot_element(elements, length, 50, 3) };

	client->rate_count = 0;
	for (unsigned k = 0; k < count; k++) {
		bool has = false;

		for (unsigned l = 0; l < 2; l++) {
			for (unsigned i = 0; lists[l] != NULL && i < lists[l][1]; i++) {
				has |= (lists[l][2 + i] & 0x7f) == (ours[k] & 0x7f);
			}
		}
		if (has) {
			client->rates[client->rate_count++] = ours[k];
		}
	}
}

static void
associate(struct hotspot *h, struct hotspot_client *client, const uint8_t *frame, size_t length, uint64_t now)
{
	const bool again = frame[0] == FRAME_REASSOC;
	const size_t fixed = again ? 34 : 28;
	const uint8_t *elements = frame + fixed, *ssid, *rsn, *ht;
	const uint8_t *from = frame + 10;
	size_t left;
	unsigned status = 0;
	int error;

	if (client == NULL) {
		send_deauth(h, from, 6);        /* a frame of one who has not authenticated */
		return;
	}
	if (length < fixed) {
		return;
	}
	left = length - fixed;
	/* associated already, and it starts over: its peer, key and handshake are the old ones' */
	if (client->phase != HOTSPOT_KNOWN) {
		leave(h, client, false);
	}
	client->capabilities = (uint16_t)le16(frame + 24);
	client->listen = (uint16_t)le16(frame + 26);
	ssid = hotspot_element(elements, left, 0, 2);
	rsn = hotspot_element(elements, left, 48, 2);
	ht = hotspot_element(elements, left, 45, 28);
	meet_rates(h, client, elements, left);
	if (ssid == NULL || ssid[1] != h->config.ssid_length || memcmp(ssid + 2, h->config.ssid, ssid[1]) != 0) {
		status = 1;
	} else if (client->rate_count == 0) {
		status = 18;
	} else if (h->config.secured) {
		status = rsn == NULL ? 40 : judge_rsn(rsn);
	}
	if (status != 0) {
		h->refused++;
		say(h, "association refused, status", client, status);
		send_association(h, from, again, status, client);
		return;
	}
	client->rsn_length = 0;
	if (h->config.secured) {
		client->rsn_length = (uint8_t)(2 + rsn[1]);
		memcpy(client->rsn, rsn, client->rsn_length);
	}
	client->qos = wmm_element(elements, left) != NULL;
	client->ht = h->config.ht && ht != NULL && client->qos && ht[5] != 0;
	if (client->ht) {
		memcpy(client->ht_element, ht + 2, sizeof(client->ht_element));
	}
	client->aid = (uint8_t)(client - h->clients + 1);
	client->phase = HOTSPOT_ASKED;
	client->since = now;
	error = h->ops.join(h->ops.context, client);
	if (error != 0) {
		h->refused++;
		say(h, "the radio has no place for it", client, (unsigned)error);
		send_association(h, from, again, 17, client);
		leave(h, client, true);
		return;
	}
	send_association(h, from, again, 0, client);
	say(h, "associated", client, client->aid);
	if (h->config.secured) {
		h->ops.random(h->ops.context, client->anonce, sizeof(client->anonce));
		client->tries = 0;
		client->due = now + 20 * MILLISECOND;   /* after the answer: that goes another way through the firmware */
	} else {
		ready(h, client, NULL, now);
	}
}

static void
action(struct hotspot *h, struct hotspot_client *client, const uint8_t *frame, size_t length)
{
	uint8_t answer[33];

	/* block-ack asked (ADDBA): declined, so the client sends one frame at a time. What goes to it is aggregated: the firmware asks */
	if (client == NULL || client->phase < HOTSPOT_ASKED || length < 33 || frame[24] != 3 || frame[25] != 0) {
		return;
	}
	(void)header(h, answer, FRAME_ACTION, frame + 10);
	answer[24] = 3;
	answer[25] = 1;
	answer[26] = frame[26];                                 /* its token */
	put_le16(answer + 27, 37);                              /* the request was declined */
	put_le16(answer + 29, le16(frame + 27) & 0x003e);       /* its TID and kind, no buffers */
	put_le16(answer + 31, 0);
	(void)h->ops.management(h->ops.context, answer, sizeof(answer));
}

void
hotspot_management(struct hotspot *h, const uint8_t *frame, size_t length, uint64_t now)
{
	const uint8_t type = length >= 24 ? frame[0] : 0xff;
	const uint8_t *from = frame + 10;
	struct hotspot_client *client;
	unsigned sequence;

	if (length < 24 || (frame[1] & 0x43) != 0 || (from[0] & 1) != 0 || memcmp(from, h->config.mac, 6) == 0) {
		return;
	}
	if (type == FRAME_PROBE) {
		probe(h, frame, length);
		return;
	}
	if (memcmp(frame + 4, h->config.mac, 6) != 0 || memcmp(frame + 16, h->config.mac, 6) != 0) {
		return;
	}
	client = hotspot_find(h, from);
	sequence = le16(frame + 22);
	if (client != NULL && (frame[1] & 0x08) != 0 && client->last_sequence == sequence) {
		return;                 /* the same frame once more: our acknowledgement was lost, not our answer */
	}
	switch (type) {
	case FRAME_AUTH:
		if (length < 30 || le16(frame + 26) != 1) {
			return;
		}
		if (le16(frame + 24) != 0) {
			send_auth(h, from, le16(frame + 24), 13);       /* open system only */
			return;
		}
		if (client != NULL) {
			leave(h, client, false);
		} else if ((client = place(h, from)) == NULL) {
			h->refused++;
			send_auth(h, from, 0, 17);
			return;
		}
		client->since = now;
		client->last_sequence = (uint16_t)sequence;
		send_auth(h, from, 0, 0);
		return;
	case FRAME_ASSOC:
	case FRAME_REASSOC:
		associate(h, client, frame, length, now);
		break;
	case FRAME_DISASSOC:
	case FRAME_DEAUTH:
		if (client != NULL) {
			say(h, "left, reason", client, length >= 26 ? le16(frame + 24) : 0);
			leave(h, client, true);
		}
		return;
	case FRAME_ACTION:
		action(h, client, frame, length);
		break;
	default:
		return;
	}
	client = hotspot_find(h, from);
	if (client != NULL) {
		client->last_sequence = (uint16_t)sequence;
	}
}

bool
hotspot_accept(struct hotspot *h, struct hotspot_client *client, const uint8_t *packet, size_t length, bool encrypted,
    unsigned tid, uint64_t pn, bool more_of_one)
{
	if (client == NULL || client->phase != HOTSPOT_READY || length < 14 || tid > 16 || memcmp(packet + 6, client->mac, 6) != 0) {
		return false;
	}
	if (!h->config.secured) {
		return !encrypted;
	}
	if (!encrypted) {
		return false;
	}
	/* (the packets of one aggregated frame share its number) */
	if (more_of_one ? pn != client->pn[tid] : pn <= client->pn[tid]) {
		h->replayed++;
		return false;
	}
	client->pn[tid] = pn;
	return true;
}

void
hotspot_tick(struct hotspot *h, uint64_t now)
{
	for (unsigned i = 0; i < HOTSPOT_CLIENTS; i++) {
		struct hotspot_client *client = &h->clients[i];

		if (client->phase == HOTSPOT_KNOWN && now - client->since > 10 * SECOND) {
			leave(h, client, true);
		} else if ((client->phase == HOTSPOT_ASKED || client->phase == HOTSPOT_KEYED) && now >= client->due) {
			if (client->tries >= 5) {
				say(h, "the handshake was never finished; stopped at message", client, client->phase == HOTSPOT_ASKED ? 2 : 4);
				send_deauth(h, client->mac, 15);
				leave(h, client, true);
				continue;
			}
			client->due = now + (client->tries == 0 ? 250 * MILLISECOND : SECOND);
			send_key(h, client);
		}
	}
}

void
hotspot_lost(struct hotspot *h, const uint8_t mac[6])
{
	struct hotspot_client *client = hotspot_find(h, mac);

	if (client != NULL) {
		say(h, "is not answering any more", client, 0);
		send_deauth(h, mac, 4);
		leave(h, client, true);
	}
}

void
hotspot_start(struct hotspot *h, const struct hotspot_config *config, const struct hotspot_ops *ops)
{
	memset(h, 0, sizeof(*h));
	h->config = *config;
	h->ops = *ops;
	if (h->config.most == 0 || h->config.most > HOTSPOT_CLIENTS) {
		h->config.most = HOTSPOT_CLIENTS;
	}
	h->ops.random(h->ops.context, h->gtk, sizeof(h->gtk));
}

void
hotspot_stop(struct hotspot *h)
{
	if (h->ops.management == NULL) {
		return;
	}
	send_deauth(h, everybody, 3);
	for (unsigned i = 0; i < HOTSPOT_CLIENTS; i++) {
		if (h->clients[i].phase != HOTSPOT_FREE) {
			leave(h, &h->clients[i], true);
		}
	}
	wipe(h, sizeof(*h));
}
