/*
 * (boot-arg wifi_sae=1) WPA3 with the WCN7880's own core: drivers/board/PeachSae.c against the standard's numbers, then whole joins of
 * PeachStation.c, PeachRsn.c and PeachWmi.c with an access point played here: SAE, the four-way handshake with WPA3's hashes, protected
 * management frames. XNU's hashes and AES: peachkernel/.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "PeachRsn.h"
#include "peachkernel.h"

static int failures;
static const char *now_testing = "";
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: %s: ", now_testing); printf(__VA_ARGS__); \
	printf(" (%s:%d)\n", __FILE__, __LINE__); failures++; } } while (0)

static unsigned
hex(const char *text, unsigned char *out)
{
	unsigned n = 0;

	for (unsigned v; sscanf(text, "%2x", &v) == 1; text += 2) {
		out[n++] = (unsigned char)v;
	}
	return n;
}
static int
is(const unsigned char *bytes, const char *text)
{
	unsigned char wanted[128];
	unsigned n = hex(text, wanted);

	return memcmp(bytes, wanted, n) == 0;
}
static unsigned word(const unsigned char *p) { return p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24; }
static void word_put(unsigned char *p, unsigned v) { for (unsigned i = 0; i < 4; i++) { p[i] = (unsigned char)(v >> (8 * i)); } }
static unsigned half(const unsigned char *p) { return p[0] | (unsigned)p[1] << 8; }
static void half_put(unsigned char *p, unsigned v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }

/* the test's own hashes and cipher first: FIPS 180, FIPS 197 */
static void
peachkernel(void)
{
	SHA1_CTX one;
	SHA256_CTX two;
	aes_encrypt_ctx key;
	unsigned char out[32], back[16], k[16], plain[16];

	now_testing = "the test's own hashes";
	SHA1Init(&one); SHA1Update(&one, "abc", 3); SHA1Final(out, &one);
	CHECK(is(out, "a9993e364706816aba3e25717850c26c9cd0d89d"), "SHA-1");
	SHA256_Init(&two); SHA256_Update(&two, "abc", 3); SHA256_Final(out, &two);
	CHECK(is(out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256");
	hex("000102030405060708090a0b0c0d0e0f", k); hex("00112233445566778899aabbccddeeff", plain);
	aes_encrypt_key128(k, &key); aes_encrypt(plain, out, &key);
	CHECK(is(out, "69c4e0d86a7b0430d8cdb78070b4c55a"), "AES-128");
	aes_decrypt(out, back, &key);
	CHECK(memcmp(back, plain, 16) == 0, "AES-128 backwards");
}

/* IEEE 802.11-2020 J.10 (as wpa_supplicant's own tests have it), RFC 4493 */
static void
vectors(void)
{
	static const char password[] = "mekmitasdigoat";
	unsigned char us[6], them[6], rand[32], mask[32], theirs[96], bad[96], confirm[32], k[16], message[64];
	PeachSae a, b;

	now_testing = "the standard's numbers";
	hex("4d3f2fffe387", us); hex("a5d8aa958e3c", them);
	hex("992465fd3daa3c60aa6565b7f62a2a7f2e12dd12f198faf4fbed89d7ff1ace94", rand);
	hex("9507a90f777a044d6a0830b91ea3d5dd70bece44e1acffb86983b5e1bf9fb322", mask);
	CHECK(peach_sae_begin_with(&a, us, them, password, 14, rand, mask) == 0, "our side made");
	CHECK(is(a.own, "2e2c0f0db52440ad146d967114ce005ce1eab0aa2c2e5c2871b774f6c2575c65"), "the commit's scalar");
	CHECK(is(a.own + 32, "d5ad9e00829707aa36ba8b859738fc961d08243505f47c035376d7ac4bc8d7b9"
	    "5083bf43827d0fc31ed778dd3671fd21a46d1091d64b6f9a1e1272621325dbe1"), "the commit's element");
	hex("591b96f3397fb945100848e7b550543b6720d88337ee93fc49fd6df7e08b5223"
	    "e71b9bb048d3873f20556953a96c91536fd8ee6ca9b4a68a148b056a909be03e"
	    "83ae208f60f8ef5537858074db06687032399862999b511e0a1552a5fea317c2", theirs);
	CHECK(peach_sae_commit(&a, theirs) == 0, "their commit taken");
	CHECK(is(a.kck, "1e733f6d9bd53256287304338831b09a39406d121017073a5c30db36f36cb81a"), "KCK");
	CHECK(is(a.pmk, "4e4dfab1a2dd8ac1a91790f953faaa452ae5c6873ab75b63605ba663f8a7fe59"), "PMK");

	/* what no honest access point sends */
	for (unsigned way = 0; way < 6; way++) {
		CHECK(peach_sae_begin_with(&a, us, them, password, 14, rand, mask) == 0, "again");
		memcpy(bad, theirs, 96);
		if (way == 0) { bad[95] ^= 1; }                 /* a point beside the curve */
		if (way == 1) { memcpy(bad, a.own, 96); }       /* our own, sent back */
		if (way == 2) { memset(bad, 0, 32); }           /* a scalar of 0, of 1, of the group's order */
		if (way == 3) { memset(bad, 0, 32); bad[31] = 1; }
		if (way == 4) { hex("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551", bad); }
		if (way == 5) { memset(bad + 32, 0xff, 64); }   /* coordinates past the prime */
		CHECK(peach_sae_commit(&a, bad) != 0, "a bad commit refused (%u)", way);
	}

	/* two sides made here: the same password, then another */
	for (unsigned same = 0; same < 2; same++) {
		CHECK(peach_sae_begin(&a, us, them, "eight or more", 13) == 0 &&
		    peach_sae_begin(&b, them, us, same ? "eight or more" : "eight or mor3", 13) == 0, "both sides");
		CHECK(peach_sae_commit(&a, b.own) == 0 && peach_sae_commit(&b, a.own) == 0, "commits exchanged");
		CHECK((memcmp(a.pmk, b.pmk, 32) == 0) == same, "the PMK, password the same %u", same);
		peach_sae_sign(&b, 7, confirm);
		CHECK((peach_sae_verify(&a, 7, confirm) == 0) == same, "the confirm, password the same %u", same);
		CHECK(peach_sae_verify(&a, 8, confirm) != 0, "a confirm counts for its number alone");
		peach_sae_sign(&a, 7, confirm);
		CHECK(peach_sae_verify(&a, 7, confirm) != 0, "our own confirm, sent back");
	}
	peach_sae_clear(&a);
	for (unsigned i = 0; i < sizeof(a); i++) {
		CHECK(((unsigned char *)&a)[i] == 0, "cleared");
	}

	hex("2b7e151628aed2a6abf7158809cf4f3c", k);
	hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411e5fbc1191a0a52ef"
	    "f69f2445df4f9b17ad2b417be66c3710", message);
	CHECK(peach_cmac(k, message, 0, NULL, 0, confirm) == 0 && is(confirm, "bb1d6929e95937287fa37d129b756746"), "CMAC of nothing");
	CHECK(peach_cmac(k, message, 16, NULL, 0, confirm) == 0 && is(confirm, "070a16b46b4d4144f79bdd9dd04a287c"), "CMAC of 16 bytes");
	CHECK(peach_cmac(k, message, 3, message + 3, 37, confirm) == 0 && is(confirm, "dfa66747de9ae63030ca32611497c827"), "of 40 in two");
	CHECK(peach_cmac(k, message, 32, message + 32, 32, confirm) == 0 && is(confirm, "51f0bebf7e3b9d92fc49741779363cfe"), "of 64 in two");
}

/* ---- the joins ---- */

static const char word_of_ours[] = "correct horse";
static const unsigned char ap[6] = { 2, 1, 1, 1, 1, 1 };
static struct access_point {
	unsigned sae, wpa2, h2e_alone;          /* what its beacon says it takes */
	unsigned wants_token, busy, deaf_confirm, says_15, signing_key;
	const char *password;
	/* what came of it */
	unsigned commits, confirms, open_auths, tokens_right, joined;
	unsigned protected_frames, protected_right, sa_answers, sa_asked, answers_sa;
	unsigned char request[512], last[512];
	unsigned request_bytes, last_bytes;
	PeachSae side;
	unsigned char ptk[48], nonce[32], station_nonce[32];
	unsigned messages, m2_right, m4_right;
	uint64_t replay, pn;
} home;
static PeachWmi wmi;
static PeachHtc htc;
static PeachHtt htt;
static PeachRx rx;
static PeachTx tx;
static PeachStation station;
static PeachRsn rsn;
static PeachHttPeer peer;
static uint64_t clock_us;
static unsigned char memory[8192] __attribute__((aligned(4096))), pool[8192] __attribute__((aligned(4096)));
static unsigned char assoc[2048], keys[3][128];
static unsigned key_count, tx_done, key_done, authorized;
static struct { unsigned char bytes[1200]; unsigned n; } events[8];
static unsigned event_count;
static const unsigned char gtk[16] = "the group's key", igtk[16] = "the signing key";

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

/* a frame of the access point's reaches the radio: WMI_MGMT_RX_EVENTID */
static void
air(const unsigned char *frame, unsigned bytes)
{
	unsigned char *e = events[event_count].bytes;
	unsigned padded = (bytes + 3) & ~3u;

	if (event_count == 8) {
		abort();
	}
	memset(e, 0, sizeof(events[0].bytes));
	word_put(e, 0x7001); word_put(e + 4, 44u << 16 | 68);
	word_put(e + 4 + 20, bytes); word_put(e + 4 + 48, (unsigned)-50);
	word_put(e + 4 + 64, wmi.radio.pdev); word_put(e + 4 + 68, 2462);
	word_put(e + 76, 17u << 16 | padded);
	memcpy(e + 80, frame, bytes);
	events[event_count++].n = 80 + padded;
}
static unsigned
frame_begin(unsigned char *f, unsigned subtype)
{
	memset(f, 0, 512);
	f[0] = (unsigned char)subtype;
	memcpy(f + 4, wmi.mac, 6); memcpy(f + 10, ap, 6); memcpy(f + 16, ap, 6);
	return 24;
}
/* the same, protected: the firmware has decrypted it, CCMP's header and signature still around the body */
static void
air_protected(unsigned subtype, const char *body, unsigned bytes)
{
	unsigned char f[512];

	frame_begin(f, subtype);
	f[1] = 0x40; f[24] = (unsigned char)++home.pn; f[27] = 0x20;
	memcpy(f + 32, body, bytes);
	air(f, 32 + bytes + 8);
}
static void
air_clear(unsigned subtype, const char *body, unsigned bytes)
{
	unsigned char f[512];

	frame_begin(f, subtype);
	memcpy(f + 24, body, bytes);
	air(f, 24 + bytes);
}

static unsigned
rsn_element(unsigned char *out)
{
	unsigned n = 0, kinds = home.sae + home.wpa2;

	n += hex("3000" "0100" "000fac04" "0100" "000fac04", out);
	half_put(out + n, kinds); n += 2;
	if (home.wpa2) { n += hex("000fac02", out + n); }
	if (home.sae) { n += hex("000fac08", out + n); }
	n += hex(!home.sae ? "0000" : home.wpa2 ? "8000" : "c000", out + n);    /* protected management frames: able, or required too */
	if (home.sae) { n += hex("0000" "000fac06", out + n); }
	out[1] = (unsigned char)(n - 2);
	return n;
}
static unsigned
elements(unsigned char *out)
{
	unsigned n = 0;

	n += hex("000454657374" "01088c1298243048606c", out);
	if (home.h2e_alone) { out[7]++; n += hex("fb", out + n); }
	n += rsn_element(out + n);
	n += hex("dd180050f2020101800003a4000027a4000042435e0062322f00", out + n);
	return n;
}

/* the station's frame reaches the access point */
static void
heard(const unsigned char *f, unsigned bytes)
{
	unsigned char r[512];
	unsigned n;

	memcpy(home.last, f, bytes); home.last_bytes = bytes;
	if (f[0] == 0xb0 && half(f + 24) == 0) {
		home.open_auths++;
		n = frame_begin(r, 0xb0); half_put(r + n + 2, 2);
		air(r, 30);
	} else if (f[0] == 0xb0 && half(f + 26) == 1) {
		const unsigned with_token = bytes == 32 + 4 + 96 && memcmp(f + 32, "\1\2\3\4", 4) == 0;

		home.commits++;
		CHECK(half(f + 24) == 3 && half(f + 28) == 0 && half(f + 30) == 19, "a commit for group 19");
		CHECK(bytes == 128 || with_token, "the commit's length %u", bytes);
		if (home.busy != 0) { home.busy--; return; }
		n = frame_begin(r, 0xb0); half_put(r + 24, 3); half_put(r + 26, 1); half_put(r + 30, 19);
		if (home.wants_token && !with_token) {
			half_put(r + 28, 76); memcpy(r + 32, "\1\2\3\4", 4);
			air(r, 36);
			return;
		}
		home.tokens_right += with_token;
		CHECK(peach_sae_begin(&home.side, ap, wmi.mac, home.password, strlen(home.password)) == 0 &&
		    peach_sae_commit(&home.side, f + bytes - 96) == 0, "the access point takes the commit");
		memcpy(r + 32, home.side.own, 96);
		air(r, 128);
	} else if (f[0] == 0xb0) {
		home.confirms++;
		CHECK(half(f + 24) == 3 && half(f + 26) == 2 && bytes == 64, "a confirm");
		const unsigned right = peach_sae_verify(&home.side, half(f + 30), f + 32) == 0;

		CHECK(right == (strcmp(home.password, word_of_ours) == 0), "our confirm verifies when the password is the same");
		if (home.deaf_confirm) { return; }
		n = frame_begin(r, 0xb0); half_put(r + 24, 3); half_put(r + 26, 2);
		if (!right && home.says_15) { half_put(r + 28, 15); air(r, 30); return; }
		half_put(r + 30, 1); peach_sae_sign(&home.side, 1, r + 32);
		air(r, 64);
	} else if (f[0] == 0) {
		memcpy(home.request, f, bytes); home.request_bytes = bytes;
		n = frame_begin(r, 0x10); half_put(r + 24, 0x0411); half_put(r + 28, 0xc001);
		n = 30 + hex("01088c1298243048606c" "dd180050f2020101800003a4000027a4000042435e0062322f00", r + 30);
		air(r, n);
	} else if (f[0] == 0xd0 && (f[1] & 0x40)) {
		home.protected_frames++;
		home.protected_right += f[27] == 0x20 && f[24] == home.protected_frames && memcmp(f + bytes - 8, "\0\0\0\0\0\0\0", 8) == 0;
		if (f[32] == 8 && f[33] == 1) { home.sa_answers++; }
		if (f[32] == 8 && f[33] == 0) {
			home.sa_asked++;
			if (home.answers_sa) {
				char body[4] = { 8, 1, (char)f[34], (char)f[35] };

				air_protected(0xd0, body, 4);
			}
		}
	}
}

int
peach_htc_send(PeachHtc *h, unsigned service, const void *bytes, size_t n)
{
	const unsigned char *c = bytes;
	unsigned id = word(c);

	(void)h; (void)service;
	if (id == 0x5003) {
		wmi.vdev_started = 1;
	} else if (id == 0x6005) {
		memcpy(assoc, c + 4, n - 4);
	} else if (id == 0x5009) {
		if (key_count < 3) { memcpy(keys[key_count++], c + 4, n - 4); }
		key_done = 1;
	} else if (id == 0x7008) {
		tx_done = 1;
		heard(memory, word(c + 4 + 24));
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
	} else if (key_done) {
		key_done = 0; wmi.key_done = 1;
	} else if (event_count != 0) {
		peach_wmi_receive(&wmi, events[0].bytes, events[0].n);
		memmove(events, events + 1, sizeof(events[0]) * --event_count);
		CHECK(wmi.error == 0, "the event is understood");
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
void peach_rx_queue_descriptor(void *q, unsigned tid, unsigned window, int ssn) { (void)q; (void)tid; (void)window; (void)ssn; }
int peach_tx_authorize(PeachTx *t, unsigned on) { (void)t; authorized = on; return 0; }
int peach_tx_bind(PeachTx *t, unsigned v, const unsigned char m[6]) { (void)v; (void)m; t->bound = 1; return 0; }

/* ---- the four-way handshake, the access point's side ---- */

static void
eapol(unsigned info, const unsigned char *data, unsigned data_bytes)
{
	unsigned char p[640] = { 0 }, mic[16];
	unsigned char *e = p + 14, *key = e + 4;
	PeachRxInfo how = { .peer = peer.peer };

	memcpy(p, wmi.mac, 6); memcpy(p + 6, ap, 6); p[12] = 0x88; p[13] = 0x8e;
	e[0] = 2; e[1] = 3; e[2] = (unsigned char)((95 + data_bytes) >> 8); e[3] = (unsigned char)(95 + data_bytes);
	key[0] = 2; key[1] = (unsigned char)(info >> 8); key[2] = (unsigned char)info; key[4] = info & 8 ? 16 : 0;
	home.replay++;
	key[12] = (unsigned char)home.replay;
	if (info & 8) { memcpy(key + 13, home.nonce, 32); }
	key[93] = (unsigned char)(data_bytes >> 8); key[94] = (unsigned char)data_bytes;
	if (data_bytes != 0) { memcpy(key + 95, data, data_bytes); }
	if (info & 0x100) {
		peach_cmac(home.ptk, e, 99 + data_bytes, NULL, 0, mic); memcpy(key + 77, mic, 16);
	}
	memcpy(how.transmitter, ap, 6);
	peach_rsn_receive(&rsn, p, 113 + data_bytes, &how);
}
/* RFC 3394 under the handshake's second key */
static unsigned
wrap(const unsigned char *plain, unsigned bytes, unsigned char *out)
{
	aes_encrypt_ctx key;
	unsigned char block[16];
	unsigned n = bytes / 8;

	aes_encrypt_key128(home.ptk + 16, &key);
	memset(out, 0xa6, 8); memcpy(out + 8, plain, bytes);
	for (unsigned j = 0; j < 6; j++) {
		for (unsigned i = 1; i <= n; i++) {
			memcpy(block, out, 8); memcpy(block + 8, out + i * 8, 8);
			aes_encrypt(block, block, &key);
			memcpy(out, block, 8); memcpy(out + i * 8, block + 8, 8);
			out[7] ^= (unsigned char)(n * j + i);
		}
	}
	return bytes + 8;
}
static void
message_3(void)
{
	unsigned char data[160] = { 0 }, wrapped[168];
	unsigned n = rsn_element(data);

	n += hex("dd16000fac010100", data + n); memcpy(data + n, gtk, 16); n += 16;
	if (home.signing_key) {
		n += hex("dd1c000fac090400" "050000000000", data + n); memcpy(data + n, igtk, 16); n += 16;
	}
	if (n % 8) { data[n] = 0xdd; n = (n + 7) & ~7u; }
	eapol(0x13c8, wrapped, wrap(data, n, wrapped));
}
int
peach_tx_eapol(PeachTx *t, const unsigned char local[6], const void *packet, size_t bytes)
{
	const unsigned char *e = (const unsigned char *)packet + 14, *key = e + 4;
	unsigned char copy[640], mic[16], context[76];
	unsigned info = (unsigned)key[1] << 8 | key[2];

	(void)local;
	t->control_pending = 0; t->control_done = t->control_acked = 1;
	home.messages++;
	if (info == 0x0108) {
		const unsigned first = memcmp(wmi.mac, ap, 6) < 0;

		memcpy(home.station_nonce, key + 13, 32);
		memcpy(context, first ? wmi.mac : ap, 6); memcpy(context + 6, first ? ap : wmi.mac, 6);
		const unsigned less = memcmp(home.nonce, home.station_nonce, 32) < 0;

		memcpy(context + 12, less ? home.nonce : home.station_nonce, 32);
		memcpy(context + 44, less ? home.station_nonce : home.nonce, 32);
		peach_kdf_sha256(home.side.pmk, 32, "Pairwise key expansion", context, 76, home.ptk, 48);
	}
	memcpy(copy, e, bytes - 14); memset(copy + 81, 0, 16);
	peach_cmac(home.ptk, copy, bytes - 14, NULL, 0, mic);
	const unsigned right = memcmp(mic, e + 81, 16) == 0;

	if (info == 0x0108) {
		/* the element of the association request, byte for byte */
		const unsigned n = key[94];
		unsigned found = 0;

		for (unsigned i = 28; i + n <= home.request_bytes; i++) { found |= memcmp(home.request + i, key + 95, n) == 0; }
		home.m2_right += right && n == 28 && found;
		message_3();
	} else if (info == 0x0308) {
		home.m4_right += right;
	} else {
		CHECK(0, "a message of kind %#x", info);
	}
	return 0;
}

/* the rounds of pk.c's worker */
static void
rounds(unsigned n)
{
	while (n-- != 0) {
		peach_htc_poll(&htc);
		peach_station_poll(&station);
		peach_rsn_poll(&rsn);
		if (peach_station_sa_due(&station)) { peach_station_sa_query(&station); }
		if (station.ba_pending) { peach_station_block_ack(&station); }
		clock_us += 1000;
	}
}

/* a join as pk.c does it: what associate() says. The handshake after it, when it went well */
static int
join(const char *what, struct access_point a, const char *password)
{
	PeachWmiRegDomain *r = &wmi.regulatory[0];
	PeachWmiBss *b = &wmi.bss[0];
	unsigned char wpa2_pmk[32] = { 1 };

	now_testing = what;
	home = a;
	memset(&wmi, 0, sizeof(wmi)); memset(&station, 0, sizeof(station)); memset(&rsn, 0, sizeof(rsn)); memset(&tx, 0, sizeof(tx));
	memset(assoc, 0, sizeof(assoc)); memset(keys, 0, sizeof(keys));
	key_count = tx_done = key_done = authorized = event_count = 0;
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
	r->rules[1].frequencies = 5490 | 5710u << 16; r->rules[1].bandwidth_power = 40 | 30 << 16;
	wmi.channel_count = wmi.bss_count = 1;
	wmi.channels[0] = (PeachWmiScanChannel){ 2462, 0, 30, 0 };
	b->frequency = 2462; b->dtim_period = 3; b->beacon_interval = 100; b->capability = 0x0411; b->rssi = -60;
	memcpy(b->bssid, ap, 6);
	b->ssid_bytes = 4; memcpy(b->ssid, "Test", 4);
	b->ie_bytes = elements(b->ies);
	peer.mapped = peer.ast_valid = peer.hash_valid = 1; peer.generation = 7;
	memcpy(peer.mac, ap, 6);
	station.wmi = &wmi; station.htt = &htt; station.rx = &rx; station.tx = &tx;
	peach_station_ba_pool = (PeachMhiDma){ .bytes = pool, .iova = 0x10000, .capacity = sizeof(pool) };
	peach_station_ba_pool_used = 0;
	memset(home.nonce, 0x5a, 32);

	peach_station_password(password, password ? strlen(password) : 0);
	int err = peach_rsn_prepare(&rsn, &station, 0, wpa2_pmk);

	if (!err) { err = peach_station_associate(&station, 0, PeachStationWpa2Psk); }
	peach_station_password(NULL, 0);
	return err;
}
static void
handshake(void)
{
	CHECK(peach_rsn_start(&rsn) == 0, "the handshake begins");
	eapol(0x0088, NULL, 0);
	rounds(12);
}

int
main(void)
{
	const struct access_point wpa3 = { .sae = 1, .password = word_of_ours, .signing_key = 1 };
	struct access_point a;
	unsigned char f[512], head[20], mac[16];
	unsigned n;

	peachkernel();
	vectors();

	peach_station_sae_enable = 0;
	CHECK(join("wifi_sae=0", wpa3, word_of_ours) != 0 && home.commits == 0 && home.open_auths == 0, "a WPA3 network is no candidate");
	a = wpa3; a.wpa2 = 1;
	CHECK(join("wifi_sae=0, a network of both", a, word_of_ours) == 0 && home.open_auths == 1 && home.commits == 0, "WPA2");
	CHECK(station.rsn_bytes == 22 && !(word(assoc + 24) & 0x08000000), "and nothing of WPA3");

	peach_station_sae_enable = 1;
	CHECK(join("a network of both", a, word_of_ours) == 0 && home.open_auths == 1 && home.commits == 0 && station.akm == 2, "WPA2 first");
	CHECK(station.rsn_bytes == 22 && !(word(assoc + 24) & 0x08000000), "and nothing of WPA3");
	CHECK(peach_rsn_start(&rsn) == 0 && !rsn.sae && rsn.pmk[0] == 1, "its handshake is WPA2's");
	CHECK(join("no password", wpa3, NULL) != 0 && home.commits == 0, "no candidate");
	a = wpa3; a.h2e_alone = 1;
	CHECK(join("hash-to-element alone", a, word_of_ours) != 0 && home.commits == 0, "no candidate");

	CHECK(join("WPA3", wpa3, word_of_ours) == 0, "joined");
	CHECK(home.commits == 1 && home.confirms == 1 && home.open_auths == 0 && station.sae_status == 2, "with SAE");
	CHECK((word(assoc + 24) & 0x08000000) != 0, "the firmware told of protected management frames");
	CHECK(station.rsn_bytes == 28 && is(station.rsn, "301a0100000fac040100000fac040100000fac08c0000000000fac06"), "the element");
	handshake();
	CHECK(home.m2_right == 1 && home.m4_right == 1 && home.messages == 2, "messages 2 and 4 (%u %u of %u)", home.m2_right, home.m4_right,
	    home.messages);
	CHECK(rsn.phase == PeachRsnConnected && authorized && !station.error, "connected (%u, %d)", rsn.phase, rsn.error);
	CHECK(key_count == 2 && memcmp(keys[0] + 108, home.ptk + 32, 16) == 0 && memcmp(keys[1] + 108, gtk, 16) == 0, "both keys");
	CHECK(station.pmf && station.igtk_there && station.igtk_pn == 5 && memcmp(station.igtk, igtk, 16) == 0, "the signing key");
	n = 0;
	for (unsigned i = 0; i < sizeof(station.sae); i++) { n |= ((unsigned char *)&station.sae)[i]; }
	CHECK(n == 0, "the exchange's secrets are gone");

	now_testing = "Block Ack, protected";
	air_clear(0xd0, "\3\0\x11\2\x10\0\0\0\0", 9); rounds(4);
	CHECK(station.ba_requests == 0 && wmi.pmf_refused == 1, "a request that is not protected is nobody's");
	air_protected(0xd0, "\3\0\x12\2\x10\0\0\0\0", 9); rounds(4);
	CHECK(station.ba_requests == 1 && station.ba_answered == 1 && home.protected_frames == 1 && home.protected_right == 1, "answered");
	CHECK(home.last_bytes == 33 + 16 && home.last[32] == 3 && home.last[33] == 1 && home.last[34] == 0x12, "with its own token");

	now_testing = "SA Query";
	air_protected(0xd0, "\x08\0\x34\x12", 4); rounds(4);
	CHECK(home.sa_answers == 1 && home.last[34] == 0x34 && home.last[35] == 0x12 && home.last_bytes == 28 + 16, "answered");
	home.answers_sa = 1;
	air_clear(0xc0, "\7\0", 2); rounds(50);
	CHECK(!station.error && home.sa_asked == 1 && station.pmf_forged == 1 && !station.sa_asking, "a forged goodbye");
	rounds(1500);
	CHECK(!station.error && home.sa_asked == 1, "and that is all of it");

	now_testing = "a broadcast goodbye";
	frame_begin(f, 0xc0); memset(f + 4, 0xff, 6); f[24] = 7;
	air(f, 26); rounds(4);
	CHECK(!station.error && station.pmf_forged == 2 && !station.sa_asking, "not signed");
	hex("4c100400" "060000000000", f + 26);
	head[0] = 0xc0; head[1] = 0; memcpy(head + 2, f + 4, 18);
	peach_cmac(igtk, head, 20, f + 24, 20, mac); memcpy(f + 36, mac, 8);
	f[36] ^= 1; air(f, 44); rounds(4);
	CHECK(!station.error && station.pmf_forged == 3, "signed wrongly");
	f[36] ^= 1; f[1] = 8; station.igtk_pn = 6; air(f, 44); rounds(4);
	CHECK(!station.error && station.pmf_forged == 4, "an old one again");
	station.igtk_pn = 5; air(f, 44); rounds(4);
	CHECK(station.error && station.on_air_status == 7, "a real one, sent a second time by the air");

	CHECK(join("a goodbye after the access point forgot us", wpa3, word_of_ours) == 0, "joined");
	handshake();
	CHECK(rsn.phase == PeachRsnConnected, "connected");
	air_clear(0xa0, "\x08\0", 2); rounds(800);
	CHECK(!station.error && home.sa_asked >= 3, "it is asked, more than once (%u)", home.sa_asked);
	rounds(500);
	CHECK(station.error && station.on_air_status == 8, "and a second later the link is lost, with the goodbye's reason");

	CHECK(join("a protected goodbye", wpa3, word_of_ours) == 0, "joined");
	handshake();
	air_protected(0xc0, "\3\0", 2); rounds(4);
	CHECK(station.error && station.on_air_status == 3, "counts at once");

	a = wpa3; a.signing_key = 0;
	CHECK(join("no signing key", a, word_of_ours) == 0, "joined");
	handshake();
	CHECK(rsn.phase == PeachRsnConnected && !station.igtk_there, "connected without");

	a = wpa3; a.wants_token = 1;
	CHECK(join("an access point under load", a, word_of_ours) == 0 && home.tokens_right == 1 && home.commits == 2, "its token brought back");
	a = wpa3; a.busy = 2;
	CHECK(join("commits lost on the air", a, word_of_ours) == 0 && home.commits == 3, "sent again");

	a = wpa3; a.password = "another password";
	CHECK(join("a wrong password", a, word_of_ours) != 0 && station.sae_status == 1 && home.request_bytes == 0, "known by the confirm");
	a.says_15 = 1;
	CHECK(join("a wrong password, said so", a, word_of_ours) != 0 && station.sae_status == 1 && station.on_air_status == 15, "status 15");
	a.deaf_confirm = 1;
	CHECK(join("a wrong password, silence", a, word_of_ours) != 0 && station.sae_status == 1 && home.confirms == 4, "asked four times");
	a = wpa3; a.busy = 99;
	CHECK(join("no answer at all", a, word_of_ours) != 0 && station.sae_status == 0 && home.commits == 5, "not the password's fault");

	printf(failures ? "%d failures\n" : "WPA3: SAE, its handshake and its management frames: ok\n", failures);
	return failures != 0;
}
