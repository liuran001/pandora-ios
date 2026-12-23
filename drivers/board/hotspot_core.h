/*
 * The access point of Personal Hotspot, without the radio: what an access point says and answers on the air (beacon, probe,
 * authentication, association), and the WPA2 handshake as the authenticator (IEEE 802.11-2020, 12.7.6), for a few clients.
 *
 * No calls to the system: the radio, the clock and the cryptography come in through struct hotspot_ops and the two functions
 * at the end (workbench/hotspot_core_test.c runs it on the host against a client of its own). One thread at a time: pk.c's.
 */
#ifndef HOTSPOT_CORE_H
#define HOTSPOT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HOTSPOT_CLIENTS         5u      /* (what misd lets in over cellular as well) */
#define HOTSPOT_FRAME_MOST      512u    /* the longest frame made here */
#define HOTSPOT_BEACON_TU       100u

struct hotspot_config {
	uint8_t mac[6];                 /* the access point's address, its BSSID */
	uint8_t ssid[32];
	uint8_t ssid_length;
	bool hidden;
	bool secured;                   /* WPA2-PSK with CCMP; else open */
	bool ht;                        /* 802.11n offered: HT20 */
	uint8_t streams;                /* 1 or 2 */
	uint16_t frequency;             /* MHz */
	uint8_t pmk[32];
	uint8_t most;                   /* clients let in, up to HOTSPOT_CLIENTS */
};

enum hotspot_phase {
	HOTSPOT_FREE,
	HOTSPOT_KNOWN,                  /* authenticated (open system), not associated */
	HOTSPOT_ASKED,                  /* associated; message 1 sent, 2 awaited */
	HOTSPOT_KEYED,                  /* message 3 sent, 4 awaited */
	HOTSPOT_READY,                  /* its data is let through */
};

struct hotspot_client {
	enum hotspot_phase phase;
	uint8_t mac[6];
	uint8_t aid;                    /* its place in the table, from 1 */
	bool qos, ht;
	uint16_t capabilities, listen;
	uint8_t rates[12], rate_count;  /* 500 kb/s, met with ours */
	uint8_t ht_element[26];         /* its HT capabilities, when ht */
	/* the handshake */
	uint8_t rsn[64], rsn_length;    /* the element of its association request: message 2 repeats it */
	uint8_t anonce[32], ptk[48];
	uint64_t replay, first_replay;  /* the counter of the last message sent, and of the first of this kind */
	unsigned tries;
	uint64_t due, since;            /* us: the next message or the end; of the phase */
	uint64_t pn[17];                /* the last packet number heard, by TID (16: none) */
	uint16_t last_sequence;         /* of its last management frame: a repeat is not a new request */
	void *radio;                    /* the glue's */
};

struct hotspot;

struct hotspot_ops {
	void *context;
	int (*management)(void *context, const uint8_t *frame, size_t length);          /* an 802.11 frame, no FCS */
	/* an EAPOL packet as Ethernet, in the clear unless the client's key is in */
	int (*eapol)(void *context, struct hotspot_client *client, const uint8_t *packet, size_t length);
	int (*join)(void *context, struct hotspot_client *client);                      /* a peer for it in the radio */
	int (*open)(void *context, struct hotspot_client *client, const uint8_t key[16]);/* its key (NULL: open) and its data on */
	void (*gone)(void *context, struct hotspot_client *client, bool was_ready);     /* the peer and its key away */
	void (*random)(void *context, void *bytes, size_t length);
	void (*say)(void *context, const char *what, const struct hotspot_client *client, unsigned value);
};

struct hotspot {
	struct hotspot_config config;
	struct hotspot_ops ops;
	struct hotspot_client clients[HOTSPOT_CLIENTS];
	uint8_t gtk[16];                /* handed out as the standard asks; nothing is ever sent under it (pk_hotspot.h) */
	unsigned refused, bad_mic, replayed;
};

void hotspot_start(struct hotspot *h, const struct hotspot_config *config, const struct hotspot_ops *ops);
/* everybody told and forgotten, the keys wiped */
void hotspot_stop(struct hotspot *h);
/* a beacon (or, with TO, a probe response). The length; TIM (may be NULL): where its TIM element is, for the firmware */
size_t hotspot_beacon(const struct hotspot *h, const uint8_t to[6], uint8_t *out, size_t room, unsigned *tim);
/* a management frame for us */
void hotspot_management(struct hotspot *h, const uint8_t *frame, size_t length, uint64_t now);
/* an EAPOL packet of a client, as Ethernet */
void hotspot_eapol(struct hotspot *h, const uint8_t *packet, size_t length, uint64_t now);
/* what is due: messages again, clients that never finished */
void hotspot_tick(struct hotspot *h, uint64_t now);
/* the radio lost a client */
void hotspot_lost(struct hotspot *h, const uint8_t mac[6]);
struct hotspot_client *hotspot_find(struct hotspot *h, const uint8_t mac[6]);
unsigned hotspot_ready_count(const struct hotspot *h);
/* may a data packet of CLIENT (Ethernet) go to the system? Its key, address and packet number */
bool hotspot_accept(struct hotspot *h, struct hotspot_client *client, const uint8_t *packet, size_t length, bool encrypted,
    unsigned tid, uint64_t pn, bool more_of_one);

/* the elements an element list is searched for: LENGTH counts its two header bytes; NULL: not there or cut */
const uint8_t *hotspot_element(const uint8_t *elements, size_t length, uint8_t id, size_t least);
bool hotspot_channel(uint16_t frequency, uint8_t *channel);

/* the cryptography: the kernel's (hotspot.c), or the test's */
void hotspot_hmac_sha1(const uint8_t *key, size_t key_length, const uint8_t *data, size_t length, uint8_t out[20]);
void hotspot_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
/* RFC 3394; LENGTH a multiple of 8, from 16; OUT has 8 more */
void hotspot_wrap(const uint8_t kek[16], const uint8_t *plain, size_t length, uint8_t *out);

#endif
