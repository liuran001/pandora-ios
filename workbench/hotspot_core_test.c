/*
 * Personal Hotspot's access point (drivers/board/hotspot_core.c) against a client written here from the standard: the client
 * finds it, authenticates, associates and does the WPA2 handshake with its own key derivation, key unwrap and signatures.
 * Then what must not get in: a wrong password, a replayed or unsigned message, other security than WPA2 with CCMP, packets in
 * the clear, old packet numbers, frames cut anywhere.
 *
 * SHA-1 and AES here are small ones of the test's own, checked first against published vectors.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/board/hotspot_core.c"

static unsigned failures;
#define CHECK(x) do { if (!(x)) { failures++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

/* ---- SHA-1, HMAC, AES-128 ---------------------------------------------------------------------------- */

static uint32_t
rol(uint32_t v, unsigned n)
{
	return v << n | v >> (32 - n);
}

static void
sha1(const uint8_t *data, size_t length, uint8_t out[20])
{
	uint32_t h[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };
	size_t total = (length + 9 + 63) / 64 * 64;
	uint8_t *m = calloc(1, total);

	memcpy(m, data, length);
	m[length] = 0x80;
	for (unsigned i = 0; i < 8; i++) {
		m[total - 1 - i] = (uint8_t)((uint64_t)length * 8 >> (8 * i));
	}
	for (size_t at = 0; at < total; at += 64) {
		uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

		for (unsigned i = 0; i < 80; i++) {
			w[i] = i < 16 ? (uint32_t)m[at + i * 4] << 24 | (uint32_t)m[at + i * 4 + 1] << 16 | (uint32_t)m[at + i * 4 + 2] << 8 |
			    m[at + i * 4 + 3] : rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		}
		for (unsigned i = 0; i < 80; i++) {
			uint32_t f = i < 20 ? (b & c) | (~b & d) : i >= 40 && i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
			uint32_t t = rol(a, 5) + f + e + w[i] + (i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6);

			e = d; d = c; c = rol(b, 30); b = a; a = t;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
	}
	for (unsigned i = 0; i < 20; i++) {
		out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
	}
	free(m);
}

void
hotspot_hmac_sha1(const uint8_t *key, size_t key_length, const uint8_t *data, size_t length, uint8_t out[20])
{
	uint8_t *m = malloc(64 + length), pad[64] = { 0 }, outer[84];

	if (key_length > 64) {
		abort();
	}
	memcpy(pad, key, key_length);
	for (unsigned i = 0; i < 64; i++) {
		m[i] = pad[i] ^ 0x36;
		outer[i] = pad[i] ^ 0x5c;
	}
	memcpy(m + 64, data, length);
	sha1(m, 64 + length, outer + 64);
	sha1(outer, sizeof(outer), out);
	free(m);
}

static uint8_t sbox[256], inverse[256];

static uint8_t
times(uint8_t a, uint8_t b)
{
	uint8_t p = 0;

	for (; b != 0; b >>= 1, a = (uint8_t)(a << 1 ^ (a & 0x80 ? 0x1b : 0))) {
		p ^= b & 1 ? a : 0;
	}
	return p;
}

static void
aes_tables(void)
{
	for (unsigned i = 0; i < 256; i++) {
		uint8_t v = 0;

		for (unsigned j = 1; j < 256 && i != 0; j++) {
			if (times((uint8_t)i, (uint8_t)j) == 1) {
				v = (uint8_t)j;
				break;
			}
		}
		v = (uint8_t)(v ^ (v << 1 | v >> 7) ^ (v << 2 | v >> 6) ^ (v << 3 | v >> 5) ^ (v << 4 | v >> 4) ^ 0x63);
		sbox[i] = v;
		inverse[v] = (uint8_t)i;
	}
}

static void
aes(const uint8_t key[16], const uint8_t in[16], uint8_t out[16], bool decrypt)
{
	uint8_t k[176], s[16], t[16], round = 1;

	memcpy(k, key, 16);
	for (unsigned i = 16; i < 176; i += 4) {
		uint8_t w[4] = { k[i - 4], k[i - 3], k[i - 2], k[i - 1] };

		if (i % 16 == 0) {
			uint8_t first = w[0];

			w[0] = sbox[w[1]] ^ round; w[1] = sbox[w[2]]; w[2] = sbox[w[3]]; w[3] = sbox[first];
			round = times(round, 2);
		}
		for (unsigned j = 0; j < 4; j++) {
			k[i + j] = k[i + j - 16] ^ w[j];
		}
	}
	memcpy(s, in, 16);
	for (unsigned r = 0; r <= 10; r++) {
		if (!decrypt) {
			if (r != 0) {
				for (unsigned i = 0; i < 16; i++) {
					t[i] = sbox[s[(i + 4 * (i % 4)) % 16]];
				}
				for (unsigned c = 0; c < 16; c += 4) {
					for (unsigned i = 0; i < 4; i++) {
						s[c + i] = r == 10 ? t[c + i] : times(t[c + i], 2) ^ times(t[c + (i + 1) % 4], 3) ^ t[c + (i + 2) % 4] ^
						    t[c + (i + 3) % 4];
					}
				}
			}
			for (unsigned i = 0; i < 16; i++) {
				s[i] ^= k[r * 16 + i];
			}
		} else {
			for (unsigned i = 0; i < 16; i++) {
				s[i] ^= k[(10 - r) * 16 + i];
			}
			if (r == 10) {
				break;
			}
			for (unsigned c = 0; c < 16; c += 4) {
				for (unsigned i = 0; i < 4; i++) {
					t[c + i] = r == 0 ? s[c + i] : times(s[c + i], 14) ^ times(s[c + (i + 1) % 4], 11) ^
					    times(s[c + (i + 2) % 4], 13) ^ times(s[c + (i + 3) % 4], 9);
				}
			}
			for (unsigned i = 0; i < 16; i++) {
				s[(i + 4 * (i % 4)) % 16] = inverse[t[i]];
			}
		}
	}
	memcpy(out, s, 16);
}

void
hotspot_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	aes(key, in, out, false);
}

static bool
unwrap(const uint8_t kek[16], const uint8_t *in, size_t length, uint8_t *out)
{
	unsigned n = (unsigned)(length / 8 - 1);
	uint8_t a[8], block[16];

	memcpy(a, in, 8);
	memcpy(out, in + 8, length - 8);
	for (int j = 5; j >= 0; j--) {
		for (unsigned i = n; i != 0; i--) {
			put_be64(block, be64(a) ^ (uint64_t)(n * (unsigned)j + i));
			memcpy(block + 8, out + (i - 1) * 8, 8);
			aes(kek, block, block, true);
			memcpy(a, block, 8);
			memcpy(out + (i - 1) * 8, block + 8, 8);
		}
	}
	return memcmp(a, "\xa6\xa6\xa6\xa6\xa6\xa6\xa6\xa6", 8) == 0;
}

static void
vectors(void)
{
	static const uint8_t fips_out[] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
	static const uint8_t rfc3394[] = { 0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8, 0xfb, 0x5a, 0x7b, 0x82,
		0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5 };
	static const uint8_t rfc2202[] = { 0xef, 0xfc, 0xdf, 0x6a, 0xe5, 0xeb, 0x2f, 0xa2, 0xd2, 0x74, 0x16, 0xd5, 0xf1, 0x84, 0xdf, 0x9c,
		0x25, 0x9a, 0x7c, 0x79 };
	uint8_t key[16], plain[16], out[24], mac[20];

	aes_tables();
	for (unsigned i = 0; i < 16; i++) {
		key[i] = (uint8_t)i;
		plain[i] = (uint8_t)(i * 0x11);
	}
	aes(key, plain, out, false);
	CHECK(memcmp(out, fips_out, 16) == 0);
	aes(key, out, out, true);
	CHECK(memcmp(out, plain, 16) == 0);
	hotspot_wrap(key, plain, 16, out);
	CHECK(memcmp(out, rfc3394, 24) == 0);
	hotspot_hmac_sha1((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, mac);
	CHECK(memcmp(mac, rfc2202, 20) == 0);
}

/* ---- the radio the access point has here -------------------------------------------------------------- */

static uint8_t aired[8][HOTSPOT_FRAME_MOST], eapol[8][512];
static size_t aired_length[8], eapol_length[8];
static unsigned aired_n, eapol_n, joins, opens, gones, gones_ready;
static uint8_t opened_key[16];
static int join_error, open_error;

static int
air(void *c, const uint8_t *frame, size_t length)
{
	(void)c;
	CHECK(length <= HOTSPOT_FRAME_MOST);
	memcpy(aired[aired_n % 8], frame, length);
	aired_length[aired_n++ % 8] = length;
	return 0;
}

static int
send_eapol(void *c, struct hotspot_client *client, const uint8_t *packet, size_t length)
{
	(void)c;
	CHECK(memcmp(packet, client->mac, 6) == 0);
	memcpy(eapol[eapol_n % 8], packet, length);
	eapol_length[eapol_n++ % 8] = length;
	return 0;
}

static int join(void *c, struct hotspot_client *client) { (void)c; (void)client; joins++; return join_error; }

static int
open_client(void *c, struct hotspot_client *client, const uint8_t key[16])
{
	(void)c; (void)client;
	opens++;
	if (key != NULL) {
		memcpy(opened_key, key, 16);
	}
	return open_error;
}

static void gone(void *c, struct hotspot_client *client, bool was) { (void)c; (void)client; gones++; gones_ready += was; }

static void
random_bytes(void *c, void *bytes, size_t length)
{
	static uint8_t next = 7;

	(void)c;
	for (size_t i = 0; i < length; i++) {
		((uint8_t *)bytes)[i] = next = (uint8_t)(next * 13 + 5);
	}
}

static struct hotspot h;
static const uint8_t ap[6] = { 0x02, 0xa, 0xb, 0xc, 0xd, 0xe };
static uint64_t now;

static void
begin(unsigned frequency, bool secured)
{
	struct hotspot_config config = { .ssid = "Phone", .ssid_length = 5, .secured = secured, .ht = true, .streams = 2,
		                         .frequency = (uint16_t)frequency, .most = 3 };
	const struct hotspot_ops ops = { .management = air, .eapol = send_eapol, .join = join, .open = open_client, .gone = gone,
		                         .random = random_bytes };

	memcpy(config.mac, ap, 6);
	memset(config.pmk, 0x42, sizeof(config.pmk));
	aired_n = eapol_n = joins = opens = gones = gones_ready = 0;
	join_error = open_error = 0;
	now = 1000000;
	hotspot_start(&h, &config, &ops);
}

/* ---- the client ---------------------------------------------------------------------------------------- */

static const uint8_t client_rsn[] = { 48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0x80, 0 };
static uint16_t sequence;

static size_t
client_header(uint8_t *f, uint8_t type, const uint8_t mac[6])
{
	memset(f, 0, 24);
	f[0] = type;
	memcpy(f + 4, ap, 6);
	memcpy(f + 10, mac, 6);
	memcpy(f + 16, ap, 6);
	put_le16(f + 22, sequence += 0x10);
	return 24;
}

static void
auth(const uint8_t mac[6])
{
	uint8_t f[30];

	(void)client_header(f, FRAME_AUTH, mac);
	memset(f + 24, 0, 6);
	f[26] = 1;
	hotspot_management(&h, f, sizeof(f), now);
}

static size_t
assoc_frame(uint8_t *f, const uint8_t mac[6], const uint8_t *rsn, size_t rsn_length, const char *ssid)
{
	size_t n = client_header(f, FRAME_ASSOC, mac);

	memcpy(f + n, "\x31\x04\x0a\x00", 4); n += 4;
	f[n++] = 0; f[n++] = (uint8_t)strlen(ssid); memcpy(f + n, ssid, strlen(ssid)); n += strlen(ssid);
	memcpy(f + n, "\x01\x08\x02\x04\x0b\x16\x0c\x12\x18\x24", 10); n += 10;
	memcpy(f + n, "\x32\x04\x30\x48\x60\x6c", 6); n += 6;
	if (rsn_length != 0) {
		memcpy(f + n, rsn, rsn_length);
	}
	n += rsn_length;
	memset(f + n, 0, 28); f[n] = 45; f[n + 1] = 26; f[n + 2] = 0x2c; f[n + 4] = 0x17; f[n + 5] = 0xff; f[n + 6] = 0xff; n += 28;
	memcpy(f + n, "\xdd\x07\x00\x50\xf2\x02\x00\x01\x00", 9); n += 9;
	return n;
}

static void
associate_client(const uint8_t mac[6])
{
	uint8_t f[256];

	hotspot_management(&h, f, assoc_frame(f, mac, client_rsn, sizeof(client_rsn), "Phone"), now);
}

static uint8_t *last_air(void) { return aired[(aired_n - 1) % 8]; }
static uint8_t *last_eapol(void) { return eapol[(eapol_n - 1) % 8]; }

static void
client_ptk(const uint8_t mac[6], uint8_t pmk_byte, const uint8_t *anonce, const uint8_t *snonce, uint8_t ptk[60])
{
	uint8_t pmk[32], d[100];
	const uint8_t *lo = memcmp(mac, ap, 6) < 0 ? mac : ap, *hi = lo == mac ? ap : mac;

	memset(pmk, pmk_byte, 32);
	memcpy(d, "Pairwise key expansion", 23);
	memcpy(d + 23, lo, 6);
	memcpy(d + 29, hi, 6);
	lo = memcmp(anonce, snonce, 32) < 0 ? anonce : snonce;
	hi = lo == anonce ? snonce : anonce;
	memcpy(d + 35, lo, 32);
	memcpy(d + 67, hi, 32);
	for (unsigned i = 0; i < 3; i++) {
		d[99] = (uint8_t)i;
		hotspot_hmac_sha1(pmk, 32, d, 100, ptk + i * 20);
	}
}

static size_t
client_message(uint8_t *p, const uint8_t mac[6], unsigned info, uint64_t replay, const uint8_t *nonce, const uint8_t *data,
    size_t data_length, const uint8_t ptk[60])
{
	uint8_t mic[20];

	memset(p, 0, 113 + data_length);
	memcpy(p, ap, 6);
	memcpy(p + 6, mac, 6);
	p[12] = 0x88; p[13] = 0x8e; p[14] = 1; p[15] = 3;
	put_be16(p + 16, (unsigned)(95 + data_length));
	p[18] = 2;
	put_be16(p + 19, info);
	put_be64(p + 23, replay);
	if (nonce != NULL) {
		memcpy(p + 31, nonce, 32);
	}
	put_be16(p + 111, (unsigned)data_length);
	if (data_length != 0) {
		memcpy(p + 113, data, data_length);
	}
	hotspot_hmac_sha1(ptk, 16, p + 14, 99 + data_length, mic);
	memcpy(p + 95, mic, 16);
	return 113 + data_length;
}

/* from nothing to connected, with the password's key made of PMK_BYTE; how far it got */
static enum hotspot_phase
connect(const uint8_t mac[6], uint8_t pmk_byte)
{
	uint8_t snonce[32], ptk[60], p[256], plain[128], mic[20], copy[256];
	unsigned before;
	uint8_t *m;
	size_t n, data;
	struct hotspot_client *c;

	memset(snonce, mac[5] ^ 0x5a, 32);
	auth(mac);
	CHECK(last_air()[0] == FRAME_AUTH && le16(last_air() + 26) == 2 && le16(last_air() + 28) == 0);
	associate_client(mac);
	CHECK(last_air()[0] == FRAME_ASSOC_ANSWER && le16(last_air() + 26) == 0 && (le16(last_air() + 28) & 0xc000) == 0xc000);
	before = eapol_n;
	hotspot_tick(&h, now);
	CHECK(eapol_n == before);
	now += 20000;
	hotspot_tick(&h, now);
	CHECK(eapol_n == before + 1);
	m = last_eapol();
	CHECK(eapol_length[(eapol_n - 1) % 8] == 113 && be16(m + 19) == 0x008a && be16(m + 21) == 16);
	client_ptk(mac, pmk_byte, m + 31, snonce, ptk);
	n = client_message(p, mac, 0x010a, be64(m + 23), snonce, client_rsn, sizeof(client_rsn), ptk);
	before = eapol_n;
	hotspot_eapol(&h, p, n, now);
	c = hotspot_find(&h, mac);
	if (eapol_n == before) {
		return c != NULL ? c->phase : HOTSPOT_FREE;
	}
	/* message 3: signed, and the group key in it under the key-encryption key */
	m = last_eapol();
	n = eapol_length[(eapol_n - 1) % 8];
	CHECK(be16(m + 19) == 0x13ca && be16(m + 16) + 18u == n);
	memcpy(copy, m, n);
	memset(copy + 95, 0, 16);
	hotspot_hmac_sha1(ptk, 16, copy + 14, n - 14, mic);
	CHECK(memcmp(mic, m + 95, 16) == 0);
	data = be16(m + 111);
	CHECK(data >= 24 && data % 8 == 0 && data + 113 == n && unwrap(ptk + 16, m + 113, data, plain));
	CHECK(memcmp(plain, our_rsn, sizeof(our_rsn)) == 0 && memcmp(plain + sizeof(our_rsn), "\xdd\x16\x00\x0f\xac\x01\x01\x00", 8) == 0 &&
	    memcmp(plain + sizeof(our_rsn) + 8, h.gtk, 16) == 0);
	n = client_message(p, mac, 0x030a, be64(m + 23), NULL, NULL, 0, ptk);
	hotspot_eapol(&h, p, n, now);
	c = hotspot_find(&h, mac);
	CHECK(c != NULL && c->phase == HOTSPOT_READY && memcmp(opened_key, ptk + 32, 16) == 0);
	hotspot_eapol(&h, p, n, now);           /* message 4 once more: nothing is installed again */
	return c != NULL ? c->phase : HOTSPOT_FREE;
}

/* ---- the scenarios --------------------------------------------------------------------------------------- */

static const uint8_t anna[6] = { 0x00, 1, 2, 3, 4, 5 }, bob[6] = { 0xf0, 1, 2, 3, 4, 6 };

static void
beacons(void)
{
	static const uint16_t on[] = { 2412, 2437, 2472, 5180, 5745 };
	uint8_t f[HOTSPOT_FRAME_MOST];

	for (unsigned i = 0; i < sizeof(on) / sizeof(on[0]); i++) {
		unsigned tim = 0;
		uint8_t channel = 0;
		size_t n, at;

		begin(on[i], true);
		CHECK(hotspot_channel(on[i], &channel));
		n = hotspot_beacon(&h, NULL, f, sizeof(f), &tim);
		CHECK(n > 100 && f[0] == 0x80 && f[tim] == 5 && f[tim + 1] == 4);
		for (at = 36; at + 2 <= n; at += 2u + f[at + 1]) {
		}
		CHECK(at == n);                 /* the elements fill it to the byte */
		CHECK(hotspot_element(f + 36, n - 36, 61, 24)[2] == channel);
		CHECK((hotspot_element(f + 36, n - 36, 3, 3) != NULL) == (on[i] < 3000));
		CHECK(judge_rsn(hotspot_element(f + 36, n - 36, 48, 2)) == 0);
	}
	CHECK(!hotspot_channel(5181, NULL) && !hotspot_channel(0, NULL) && !hotspot_channel(2413, NULL));
	CHECK(hotspot_beacon(&h, NULL, f, 100, NULL) == 0);
}

static void
probes(void)
{
	uint8_t f[64];
	size_t n;

	begin(2437, true);
	n = client_header(f, FRAME_PROBE, anna);
	memset(f + 4, 0xff, 6);
	memset(f + 16, 0xff, 6);
	memcpy(f + n, "\x00\x00\x01\x01\x02", 5);
	hotspot_management(&h, f, n + 5, now);
	CHECK(aired_n == 1 && last_air()[0] == FRAME_PROBE_ANSWER && memcmp(last_air() + 4, anna, 6) == 0);
	memcpy(f + n, "\x00\x05Other", 7);
	hotspot_management(&h, f, n + 7, now);
	CHECK(aired_n == 1);
	h.config.hidden = true;
	memcpy(f + n, "\x00\x00", 2);
	hotspot_management(&h, f, n + 2, now);
	CHECK(aired_n == 1);
	memcpy(f + n, "\x00\x05Phone", 7);
	hotspot_management(&h, f, n + 7, now);
	CHECK(aired_n == 2 && last_air()[37] == 5);
	{
		uint8_t b[HOTSPOT_FRAME_MOST];

		CHECK(hotspot_beacon(&h, NULL, b, sizeof(b), NULL) != 0 && b[36] == 0 && b[37] == 0);
	}
}

static void
connecting(void)
{
	struct hotspot_client *c;
	uint8_t packet[64] = { 0 }, f[40];
	size_t n;

	begin(5180, true);
	CHECK(connect(anna, 0x42) == HOTSPOT_READY && opens == 1);
	CHECK(connect(bob, 0x42) == HOTSPOT_READY && opens == 2 && hotspot_ready_count(&h) == 2);
	c = hotspot_find(&h, anna);
	CHECK(c != NULL && c->ht && c->qos && c->rate_count == 8 && c->aid == 1);

	/* its data: under the key, its own address, each number once */
	memcpy(packet + 6, anna, 6);
	CHECK(hotspot_accept(&h, c, packet, 60, true, 0, 5, false));
	CHECK(!hotspot_accept(&h, c, packet, 60, true, 0, 5, false));
	CHECK(hotspot_accept(&h, c, packet, 60, true, 0, 5, true));
	CHECK(!hotspot_accept(&h, c, packet, 60, true, 0, 4, false));
	CHECK(hotspot_accept(&h, c, packet, 60, true, 6, 4, false));
	CHECK(!hotspot_accept(&h, c, packet, 60, false, 0, 9, false));
	packet[11] ^= 1;
	CHECK(!hotspot_accept(&h, c, packet, 60, true, 0, 9, false));

	/* block-ack asked: declined with its token */
	n = client_header(f, FRAME_ACTION, anna);
	memcpy(f + n, "\x03\x00\x07\x02\x10\x00\x00\x00\x00", 9);
	hotspot_management(&h, f, n + 9, now);
	CHECK(last_air()[0] == FRAME_ACTION && last_air()[25] == 1 && last_air()[26] == 7 && le16(last_air() + 27) == 37);

	/* it starts over: the old peer goes first; and it leaves */
	CHECK(connect(anna, 0x42) == HOTSPOT_READY && gones == 1 && gones_ready == 1);
	n = client_header(f, FRAME_DEAUTH, anna);
	f[n] = 3; f[n + 1] = 0;
	hotspot_management(&h, f, n + 2, now);
	CHECK(hotspot_find(&h, anna) == NULL && gones == 2);
	hotspot_lost(&h, bob);
	CHECK(hotspot_ready_count(&h) == 0 && gones == 3 && last_air()[0] == FRAME_DEAUTH);
	hotspot_stop(&h);
	CHECK(memcmp(last_air() + 4, "\xff\xff\xff\xff\xff\xff", 6) == 0);
}

static void
wrong(void)
{
	uint8_t f[256], p[256], ptk[60] = { 0 }, rsn[sizeof(client_rsn)];
	unsigned before;
	size_t n;

	/* another password: message 2 is not taken, the messages repeat, and it is sent away */
	begin(2437, true);
	CHECK(connect(anna, 0x43) == HOTSPOT_ASKED && opens == 0 && h.bad_mic == 1);
	before = eapol_n;
	for (unsigned i = 0; i < 10; i++) {
		now += 1000000;
		hotspot_tick(&h, now);
	}
	CHECK(eapol_n == before + 4 && hotspot_find(&h, anna) == NULL && gones == 1 && last_air()[0] == FRAME_DEAUTH);

	/* an answer to a message never sent, an answer not signed, and one longer than it is */
	auth(anna);
	associate_client(anna);
	now += 20000;
	hotspot_tick(&h, now);
	n = client_message(p, anna, 0x010a, 77, ptk, client_rsn, sizeof(client_rsn), ptk);
	hotspot_eapol(&h, p, n, now);
	CHECK(h.replayed == 1);
	n = client_message(p, anna, 0x000a, be64(last_eapol() + 23), ptk, client_rsn, sizeof(client_rsn), ptk);
	hotspot_eapol(&h, p, n, now);
	put_be16(p + 111, 200);
	hotspot_eapol(&h, p, n, now);
	put_be16(p + 16, 900);
	hotspot_eapol(&h, p, n, now);
	CHECK(hotspot_find(&h, anna)->phase == HOTSPOT_ASKED && opens == 0);

	/* TKIP, WPA3 only, no security, another network, not authenticated */
	begin(2437, true);
	auth(anna);
	memcpy(rsn, client_rsn, sizeof(rsn));
	rsn[13] = 2;
	hotspot_management(&h, f, assoc_frame(f, anna, rsn, sizeof(rsn), "Phone"), now);
	CHECK(le16(last_air() + 26) == 42);
	rsn[13] = 4;
	rsn[19] = 8;
	hotspot_management(&h, f, assoc_frame(f, anna, rsn, sizeof(rsn), "Phone"), now);
	CHECK(le16(last_air() + 26) == 43);
	hotspot_management(&h, f, assoc_frame(f, anna, rsn, 0, "Phone"), now);
	CHECK(le16(last_air() + 26) == 40);
	hotspot_management(&h, f, assoc_frame(f, anna, client_rsn, sizeof(client_rsn), "Phones"), now);
	CHECK(le16(last_air() + 26) == 1 && joins == 0);
	hotspot_management(&h, f, assoc_frame(f, bob, client_rsn, sizeof(client_rsn), "Phone"), now);
	CHECK(last_air()[0] == FRAME_DEAUTH && joins == 0);

	/* the radio has no room, or does not take the key */
	join_error = 5;
	associate_client(anna);
	CHECK(le16(last_air() + 26) == 17 && hotspot_find(&h, anna) == NULL);
	join_error = 0;

	/* more than are let in: the fourth waits until one that never went on is gone */
	begin(2437, true);
	for (uint8_t i = 0; i < 4; i++) {
		uint8_t mac[6] = { 0, 9, 9, 9, 9, i };

		auth(mac);
		if (i < 3) {
			associate_client(mac);
			CHECK(le16(last_air() + 26) == 0);
		} else {
			CHECK(le16(last_air() + 28) == 17);
		}
	}

	/* frames and messages cut anywhere */
	begin(2437, true);
	for (n = 0; n < 130; n++) {
		uint8_t *cut = malloc(n ? n : 1);

		auth(anna);
		(void)assoc_frame(f, anna, client_rsn, sizeof(client_rsn), "Phone");
		memcpy(cut, f, n);
		hotspot_management(&h, cut, n, now);
		(void)client_message(p, anna, 0x010a, 1, ptk, client_rsn, sizeof(client_rsn), ptk);
		memcpy(cut, p, n);
		hotspot_eapol(&h, cut, n, now);
		free(cut);
	}
	CHECK(opens == 0);
}

static void
open_network(void)
{
	uint8_t f[256], packet[64] = { 0 };

	begin(2437, false);
	auth(anna);
	hotspot_management(&h, f, assoc_frame(f, anna, client_rsn, 0, "Phone"), now);
	CHECK(opens == 1 && hotspot_ready_count(&h) == 1 && eapol_n == 0);
	memcpy(packet + 6, anna, 6);
	CHECK(hotspot_accept(&h, hotspot_find(&h, anna), packet, 60, false, 0, 0, false));
	/* a repeat of the association is not a new one */
	f[1] |= 8;
	hotspot_management(&h, f, assoc_frame(f, anna, client_rsn, 0, "Phone"), now);
	CHECK(joins == 2);
	f[1] |= 8;
	hotspot_management(&h, f, 90, now);
	CHECK(joins == 2 && hotspot_ready_count(&h) == 1);
}

int
main(void)
{
	vectors();
	beacons();
	probes();
	connecting();
	wrong();
	open_network();
	printf("hotspot_core_test: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
