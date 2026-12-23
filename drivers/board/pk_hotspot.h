/*
 * (Personal Hotspot, boot-arg hotspot) the radio of hotspot.c's access point: a part of pk.c, which includes it once; all but the
 * two functions that leave word run on the Wi-Fi thread.
 *
 * When wifid starts the access point: vdev 3, type access point, on the channel asked for, its beacons sent by the firmware from
 * a template; what its clients say comes as management frames and packets of their own peers, and hotspot_core.c answers. The
 * radio serves either a network we are in or our own: with a station joined (or AirDrop's vdevs made) the firmware is started
 * afresh first, some ten seconds, and joins and scans are turned down until the access point is off again.
 *
 * To the clients everything goes to one at a time, broadcasts as well, as a copy to each under its own key: the group key is
 * handed out but nothing is sent under it, so none of the firmware's multicast path is needed (what hostapd calls
 * multicast_to_unicast; for a handful of clients it costs next to nothing).
 */
#include "hotspot_link.h"

#define PK_HOTSPOT_VDEV 3u
#define PK_HOTSPOT_Q    512u
#define PK_HOTSPOT_KEYS 8u
#define PK_HOTSPOT_QUEUES 64u           /* receive queues for so many associations; see wifi_hotspot_queues */
#define PK_HOTSPOT_TURN 64u

static LCK_GRP_DECLARE(pk_hotspot_grp, "hakios_pk_hotspot");
static LCK_MTX_DECLARE(pk_hotspot_lock, &pk_hotspot_grp);
/* under the lock: what is asked, and the packets for the clients */
static struct hotspot_config pk_hotspot_config;
static bool pk_hotspot_want;
static unsigned pk_hotspot_asked;
static struct pk_hotspot_packet { uint16_t length; uint8_t bytes[HAKIOS_NET_FRAME_MAX]; } *pk_hotspot_q;
static unsigned pk_hotspot_head, pk_hotspot_count;
/* the thread's */
static unsigned pk_hotspot_done;        /* the word of pk_hotspot_asked that was acted on */
static bool pk_hotspot_up;
static unsigned pk_hotspot_pass;        /* pk_awdl_epoch it was made in */
static unsigned pk_hotspot_failures;    /* firmware restarts under it; two good minutes forget them */
static uint64_t pk_hotspot_since;
static struct hotspot pk_hotspot;
static unsigned pk_hotspot_lmac, pk_hotspot_pdev;
static unsigned pk_hotspot_slots;       /* management frames with the firmware, a bit each */
static uint64_t pk_hotspot_slot_at[PEACH_WMI_EXTRA_TX];
static unsigned pk_hotspot_told;        /* clients iOS knows of, a bit each */
static struct { uint16_t length; uint8_t bytes[512]; } pk_hotspot_keys[PK_HOTSPOT_KEYS];
static unsigned pk_hotspot_keys_head, pk_hotspot_keys_count;
static struct pk_hotspot_packet pk_hotspot_now;         /* the packet being sent, and the next client a broadcast goes to */
static unsigned pk_hotspot_now_next;
static bool pk_hotspot_now_all;
static PeachMhiDma pk_hotspot_pool;
static struct { uint64_t left; bool used; } pk_hotspot_queue[PK_HOTSPOT_QUEUES];
static uint64_t pk_hotspot_rx, pk_hotspot_rx_refused, pk_hotspot_tx, pk_hotspot_tx_unknown;
static unsigned pk_hotspot_refused, pk_hotspot_air_full, pk_hotspot_air[4];

int
pk_hotspot_ask(const struct hotspot_config *config)
{
	if (pk_hotspot_q == NULL) {
		return ENXIO;
	}
	lck_mtx_lock(&pk_hotspot_lock);
	/* (wifid says "off" once as it starts: no news) */
	if (config != NULL || pk_hotspot_want) {
		pk_hotspot_want = config != NULL;
		if (config != NULL) {
			pk_hotspot_config = *config;
		}
		pk_hotspot_asked++;
	}
	lck_mtx_unlock(&pk_hotspot_lock);
	return 0;
}

int
pk_hotspot_send(const void *packet, size_t length)
{
	int error = ENOBUFS;

	if (pk_hotspot_q == NULL || length < 14 || length > HAKIOS_NET_FRAME_MAX) {
		return EINVAL;
	}
	lck_mtx_lock(&pk_hotspot_lock);
	if (!pk_hotspot_up) {
		error = ENETDOWN;
	} else if (pk_hotspot_count < PK_HOTSPOT_Q) {
		struct pk_hotspot_packet *q = &pk_hotspot_q[(pk_hotspot_head + pk_hotspot_count++) % PK_HOTSPOT_Q];

		q->length = (uint16_t)length;
		memcpy(q->bytes, packet, length);
		error = 0;
	} else {
		pk_hotspot_refused++;
	}
	lck_mtx_unlock(&pk_hotspot_lock);
	return error;
}

/* our network is asked for or on the air: no other one, and no AirDrop */
static bool
wifi_hotspot_holds(void)
{
	return pk_hotspot_want || pk_hotspot_up;
}

/* ---- what hotspot_core.c asks of the radio ---- */

static int
wifi_hotspot_air(void *c, const uint8_t *frame, size_t length)
{
	unsigned slot;
	int err = peach_wmi_extra_queue(&wifi_wmi, frame, length, PK_HOTSPOT_VDEV, wifi_wmi.ap.frequency, 0, &slot);

	(void)c;
	if (err == 0) {
		pk_hotspot_slots |= 1u << slot;
		pk_hotspot_slot_at[slot] = wifi_now(NULL);
	} else {
		pk_hotspot_air_full++;
	}
	return err;
}

static int
wifi_hotspot_key_message(void *c, struct hotspot_client *client, const uint8_t *packet, size_t length)
{
	const PeachHttPeer *peer = peach_htt_peer(&wifi_htt, PK_HOTSPOT_VDEV, client->mac);

	(void)c;
	return peer == NULL ? ENOENT :
	    peach_tx_client(&wifi_tx, peer, pk_hotspot_lmac, pk_hotspot_pdev, packet, length, client->qos ? 6 : 0, 1);
}

/*
 * Receive queue descriptors for one association. The hardware may keep one cached after its peer is gone, so a used one rests for
 * a minute before it is written again; with all of them resting nobody is let in.
 */
static int
wifi_hotspot_queues(struct hotspot_client *client, PeachMhiDma *out)
{
	const size_t each = (PEACH_RX_QUEUE_BYTES + 127u) & ~(size_t)127u;
	const uint64_t t = wifi_now(NULL);

	if (pk_hotspot_pool.bytes == NULL) {
		WIFI_TRY(wifi_allocate_dma(NULL, each * PK_HOTSPOT_QUEUES, &pk_hotspot_pool));
	}
	for (unsigned i = 0; i < PK_HOTSPOT_QUEUES; i++) {
		if (pk_hotspot_queue[i].used || (pk_hotspot_queue[i].left != 0 && t - pk_hotspot_queue[i].left < 60000000)) {
			continue;
		}
		*out = (PeachMhiDma){ (unsigned char *)pk_hotspot_pool.bytes + i * each, pk_hotspot_pool.iova + i * each, each };
		memset(out->bytes, 0, each);
		for (unsigned tid = 0; tid <= 16; tid++) {
			peach_rx_queue_descriptor((unsigned char *)out->bytes + tid * 512u, tid, 0, -1);
		}
		wifi_barrier(NULL);
		pk_hotspot_queue[i].used = true;
		client->radio = &pk_hotspot_queue[i];
		return 0;
	}
	return ENOMEM;
}

static void
wifi_hotspot_queues_free(struct hotspot_client *client)
{
	unsigned i = client->radio == NULL ? PK_HOTSPOT_QUEUES :
	    (unsigned)((__typeof__(&pk_hotspot_queue[0]))client->radio - pk_hotspot_queue);

	if (i < PK_HOTSPOT_QUEUES) {
		pk_hotspot_queue[i].used = false;
		pk_hotspot_queue[i].left = wifi_now(NULL);
	}
	client->radio = NULL;
}

static int
wifi_hotspot_join(void *c, struct hotspot_client *client)
{
	/* the least time between two frames of an aggregate, as the firmware takes it (us; ath12k_parse_mpdudensity) */
	static const uint8_t density[8] = { 0, 1, 1, 1, 2, 4, 8, 16 };
	PeachWmiAssociation a = { .aid = client->aid, .capabilities = client->capabilities, .qos = client->qos,
		                  .protected_network = pk_hotspot.config.secured, .rate_count = client->rate_count };
	PeachMhiDma queues;
	int err;

	(void)c;
	memcpy(a.rates, client->rates, client->rate_count);
	if (client->ht) {
		const uint8_t *e = client->ht_element;
		const unsigned caps = e[0] | (unsigned)e[1] << 8;

		a.ht = 1;
		a.ht_caps = caps & 0x002c;              /* its SM power save, the short guard interval */
		a.ht_max_mpdu = (1u << (13 + (e[2] & 3))) - 1;
		a.ht_density = density[(e[2] >> 2) & 7];
		a.ht_rate_caps = 0x08 | (caps & 0x20 ? 0x04 : 0);
		a.ht_nss = 1;
		for (unsigned i = 0; i < 8; i++) {
			if (e[3] & (1u << i)) {
				a.ht_rates[a.ht_rate_count++] = (uint8_t)i;
			}
		}
		if (pk_hotspot.config.streams >= 2 && e[4] == 0xff && (caps & 0x0c) == 0x0c) {
			for (unsigned i = 8; i < 16; i++) {
				a.ht_rates[a.ht_rate_count++] = (uint8_t)i;
			}
			a.ht_nss = 2;
			a.ht_rate_caps |= 0x01;
		}
	}
	err = wifi_hotspot_queues(client, &queues);
	if (err == 0) {
		err = peach_wmi_ap_client(&wifi_wmi, &wifi_htt, client->mac, &a, client->listen, queues);
	}
	pk_note("hotspot: a client's peer: %d (%u rates, 802.11n %u, %u streams, WMM %u)", err, a.rate_count, a.ht, a.ht_nss, a.qos);
	return err;
}

static int
wifi_hotspot_open(void *c, struct hotspot_client *client, const uint8_t key[16])
{
	int err = key != NULL ? peach_wmi_ap_key(&wifi_wmi, client->mac, 0, 0, key) : 0;

	(void)c;
	if (err == 0) {
		err = peach_wmi_ap_authorize(&wifi_wmi, client->mac, key != NULL);
	}
	return err;
}

static void
wifi_hotspot_tell_gone(unsigned i, const uint8_t mac[6])
{
	if (pk_hotspot_told & (1u << i)) {
		pk_hotspot_told &= ~(1u << i);
		board_hotspot_client(mac, 0, hotspot_ready_count(&pk_hotspot));
	}
}

static void
wifi_hotspot_gone(void *c, struct hotspot_client *client, bool was_ready)
{
	const PeachHttPeer *peer = peach_htt_peer(&wifi_htt, PK_HOTSPOT_VDEV, client->mac);

	(void)c;
	(void)was_ready;
	if (peer != NULL) {
		int err = peach_wmi_ap_client_gone(&wifi_wmi, &wifi_htt, client->mac);

		if (err) {
			pk_note("hotspot: a client's peer is not taken away: %d", err);
		}
	}
	wifi_hotspot_queues_free(client);
	wifi_hotspot_tell_gone((unsigned)(client - pk_hotspot.clients), client->mac);
}

static void wifi_hotspot_random(void *c, void *bytes, size_t length) { (void)c; read_random(bytes, (u_int)length); }

static void
wifi_hotspot_say(void *c, const char *what, const struct hotspot_client *client, unsigned value)
{
	(void)c;
	/* (a client by its place, not by its address) */
	pk_note("hotspot: client %u %s %u", client != NULL ? (unsigned)(client - pk_hotspot.clients) + 1 : 0, what, value);
}

/* ---- packets ---- */

/* one of a client's packets, from the receive ring (inside any wait for the firmware: nothing here may wait) */
static void
wifi_hotspot_receive(const uint8_t *packet, size_t bytes, const PeachRxInfo *info)
{
	struct hotspot_client *client;
	const PeachHttPeer *peer;

	if (!pk_hotspot_up || bytes < 14 || info->vdev != PK_HOTSPOT_VDEV ||
	    (client = hotspot_find(&pk_hotspot, packet + 6)) == NULL ||
	    (peer = peach_htt_peer(&wifi_htt, PK_HOTSPOT_VDEV, client->mac)) == NULL || peer->peer != info->peer) {
		pk_hotspot_rx_refused++;
		return;
	}
	if (packet[12] == 0x88 && packet[13] == 0x8e) {
		if (pk_hotspot_keys_count < PK_HOTSPOT_KEYS && bytes <= sizeof(pk_hotspot_keys[0].bytes)) {
			unsigned k = (pk_hotspot_keys_head + pk_hotspot_keys_count++) % PK_HOTSPOT_KEYS;

			pk_hotspot_keys[k].length = (uint16_t)bytes;
			memcpy(pk_hotspot_keys[k].bytes, packet, bytes);
		}
		return;
	}
	if (!hotspot_accept(&pk_hotspot, client, packet, bytes, info->encrypted, info->tid, info->pn, info->amsdu > 1)) {
		pk_hotspot_rx_refused++;
		return;
	}
	pk_hotspot_rx++;
	if (!(packet[0] & 1)) {
		const struct hotspot_client *other = hotspot_find(&pk_hotspot, packet);

		if (other != NULL && other != client && other->phase == HOTSPOT_READY) {
			(void)pk_hotspot_send(packet, bytes);   /* from one client to another: the bridge does not send back where it came from */
			return;
		}
	}
	board_hotspot_input(packet, bytes);
}

static int
wifi_hotspot_one(struct hotspot_client *client)
{
	const PeachHttPeer *peer = peach_htt_peer(&wifi_htt, PK_HOTSPOT_VDEV, client->mac);

	return peer == NULL ? 0 : peach_tx_client(&wifi_tx, peer, pk_hotspot_lmac, pk_hotspot_pdev, pk_hotspot_now.bytes,
	           pk_hotspot_now.length, 0, 0);
}

static int
wifi_hotspot_transmit(void)
{
	for (unsigned turn = 0; turn < PK_HOTSPOT_TURN; turn++) {
		int err = 0;

		if (pk_hotspot_now.length == 0) {
			lck_mtx_lock(&pk_hotspot_lock);
			if (pk_hotspot_count != 0) {
				const struct pk_hotspot_packet *q = &pk_hotspot_q[pk_hotspot_head];

				pk_hotspot_now.length = q->length;
				memcpy(pk_hotspot_now.bytes, q->bytes, q->length);
				pk_hotspot_now_next = 0;
				pk_hotspot_now_all = q->bytes[0] & 1;
				pk_hotspot_head = (pk_hotspot_head + 1) % PK_HOTSPOT_Q;
				pk_hotspot_count--;
			}
			lck_mtx_unlock(&pk_hotspot_lock);
		}
		if (pk_hotspot_now.length == 0) {
			return 0;
		}
		if (pk_hotspot_now_all) {
			/* to everybody: to each, addressed to it; where the ring was full it goes on next time */
			for (; pk_hotspot_now_next < HOTSPOT_CLIENTS; pk_hotspot_now_next++) {
				struct hotspot_client *client = &pk_hotspot.clients[pk_hotspot_now_next];

				if (client->phase != HOTSPOT_READY || memcmp(client->mac, pk_hotspot_now.bytes + 6, 6) == 0) {
					continue;
				}
				memcpy(pk_hotspot_now.bytes, client->mac, 6);
				if ((err = wifi_hotspot_one(client)) != 0) {
					break;
				}
			}
		} else {
			struct hotspot_client *client = hotspot_find(&pk_hotspot, pk_hotspot_now.bytes);

			if (client != NULL && client->phase == HOTSPOT_READY) {
				err = wifi_hotspot_one(client);
			} else {
				pk_hotspot_tx_unknown++;
			}
		}
		if (err == PeachCeFull) {
			return 0;
		}
		pk_hotspot_now.length = 0;
		pk_hotspot_tx += err == 0;
		if (err && wifi_tx.error) {
			return wifi_tx.error;
		}
	}
	return 0;
}

/* ---- on and off ---- */

static void
wifi_hotspot_forget(int error, bool radio)
{
	if (radio) {
		hotspot_stop(&pk_hotspot);
		(void)peach_wmi_pump(&wifi_wmi, 50000);         /* (its last word goes out first) */
		if (!wifi_wmi.error) {
			int err = peach_wmi_ap_stop(&wifi_wmi);

			pk_note("hotspot: the access point is stopped: %d", err);
		}
	} else {
		/* the firmware went, and all of it with it */
		for (unsigned i = 0; i < HOTSPOT_CLIENTS; i++) {
			struct hotspot_client *client = &pk_hotspot.clients[i];

			if (client->phase != HOTSPOT_FREE) {
				uint8_t mac[6];

				memcpy(mac, client->mac, 6);
				client->phase = HOTSPOT_FREE;
				wifi_hotspot_queues_free(client);
				wifi_hotspot_tell_gone(i, mac);
			}
		}
		pk_hotspot_slots = 0;
		memset_s(&pk_hotspot, sizeof(pk_hotspot), 0, sizeof(pk_hotspot));
	}
	peach_rx_ap_vdev = 0;
	pk_hotspot_keys_count = pk_hotspot_told = 0;
	pk_hotspot_now.length = 0;
	lck_mtx_lock(&pk_hotspot_lock);
	pk_hotspot_up = false;
	pk_hotspot_count = 0;
	lck_mtx_unlock(&pk_hotspot_lock);
	board_hotspot_state(0, error);
}

static int
wifi_hotspot_start(struct hotspot_config *config)
{
	static const uint16_t instead[] = { 2437, 2412, 2462, 5180, 5745 };
	const struct hotspot_ops ops = { NULL, wifi_hotspot_air, wifi_hotspot_key_message, wifi_hotspot_join, wifi_hotspot_open,
		                         wifi_hotspot_gone, wifi_hotspot_random, wifi_hotspot_say };
	PeachWmiApSetup setup;
	uint8_t beacon[HOTSPOT_FRAME_MOST];
	unsigned tim = 0, asked = config->frequency;
	size_t length;
	int err;

	if (wifi_tx.bound || wifi_wmi.vdev_start_sent || (pk_awdl_stage != 0 && pk_awdl_pass == pk_awdl_epoch)) {
		unsigned char mac[6];

		pk_note("hotspot: the radio is in a network (or AirDrop's vdevs are made): the firmware starts afresh first");
		wifi_net_state = PeachNetReady;
		peach_net_status(&wifi_wmi, wifi_net_state, ENETDOWN);
		peach_rsn_clear(&wifi_rsn);
		memcpy(mac, wifi_wmi.mac, sizeof(mac));
		err = wifi_restart_mission(wifi_wlfw.calibration);
		if (!err && memcmp(mac, wifi_wmi.mac, sizeof(mac)) != 0) {
			err = EIO;
		}
		if (err) {
			wifi_wmi.error = wifi_wmi.error ? wifi_wmi.error : err;
			return err;
		}
	}
	for (unsigned i = 0; !peach_wmi_ap_channel(&wifi_wmi, config->frequency); i++) {
		if (i == sizeof(instead) / sizeof(instead[0])) {
			return ENODEV;
		}
		config->frequency = instead[i];
	}
	config->streams = wifi_wmi.radio.tx_chains == 3 && wifi_wmi.radio.rx_chains == 3 ? 2 : 1;
	setup = (PeachWmiApSetup){ .frequency = config->frequency, .streams = config->streams, .ht = config->ht,
		                   .hidden = config->hidden, .secured = config->secured, .ssid_bytes = config->ssid_length };
	memcpy(setup.ssid, config->ssid, config->ssid_length);
	err = peach_wmi_ap_start(&wifi_wmi, PK_HOTSPOT_VDEV, config->mac, &setup);
	pk_note("hotspot: access point, vdev %u on %u MHz (asked: %u), %u streams, 802.11n %u: %d (step %u, status %#x, pdev %u)",
	    PK_HOTSPOT_VDEV, config->frequency, asked, config->streams, config->ht, err, wifi_wmi.pt_step, wifi_wmi.pt_status,
	    wifi_wmi.pt_pdev);
	if (err) {
		return err;
	}
	pk_hotspot_pdev = wifi_wmi.radio.pdev;
	pk_hotspot_lmac = wifi_wmi.radio.lmac;
	if (wifi_second_mode && wifi_wmi.ap.pdev == wifi_wmi.dual_pdev) {
		/* it is on the second MAC (awdl=1): that one's receive path, as AirDrop's */
		pk_hotspot_pdev = wifi_wmi.dual_pdev;
		pk_hotspot_lmac = wifi_wmi.dual_lmac;
		if (!wifi_second_up) {
			err = wifi_second_all();
		}
		if (!err && wifi_rx.second == NULL) {
			err = wifi_second_dst();
		}
	} else if (wifi_wmi.ap.pdev != wifi_wmi.radio.pdev) {
		err = EXDEV;
	}
	hotspot_start(&pk_hotspot, config, &ops);
	length = hotspot_beacon(&pk_hotspot, NULL, beacon, sizeof(beacon), &tim);
	if (!err) {
		err = peach_wmi_ap_beacon(&wifi_wmi, beacon, length, tim);
	}
	if (!err) {
		err = peach_wmi_ap_up(&wifi_wmi);
	}
	if (!err) {
		err = peach_wmi_pump(&wifi_wmi, 100000);
	}
	if (err) {
		if (!wifi_wmi.error) {
			(void)peach_wmi_ap_stop(&wifi_wmi);
		}
		return err;
	}
	if (config->secured) {
		int said = peach_wmi_ap_key(&wifi_wmi, config->mac, 1, 1, pk_hotspot.gtk);

		pk_note("hotspot: the group key in the radio: %d (nothing is sent under it)", said);
	}
	pk_hotspot_rx = pk_hotspot_rx_refused = pk_hotspot_tx = pk_hotspot_tx_unknown = 0;
	pk_hotspot_pass = pk_awdl_epoch;
	pk_hotspot_since = wifi_now(NULL);
	peach_rx_ap_vdev = PK_HOTSPOT_VDEV;
	lck_mtx_lock(&pk_hotspot_lock);
	pk_hotspot_count = 0;
	pk_hotspot_up = true;
	lck_mtx_unlock(&pk_hotspot_lock);
	pk_note("hotspot: RUNNING on %u MHz, beacon of %lu bytes, TIM at %u, pdev %u MAC %u", config->frequency, (unsigned long)length,
	    tim, pk_hotspot_pdev, pk_hotspot_lmac);
	board_hotspot_state(1, 0);
	return wifi_wmi.error;
}

/* the firmware's answers to the management frames: their places are free again (the last ones come once the vdev is stopped) */
static void
wifi_hotspot_answers(void)
{
	static unsigned pass;

	if (pass != pk_awdl_epoch) {
		pass = pk_awdl_epoch;           /* (another firmware: it holds none of them) */
		pk_hotspot_slots = 0;
	}
	for (unsigned slot = 0; pk_hotspot_slots != 0 && slot < PEACH_WMI_EXTRA_TX; slot++) {
		int status;

		if (!(pk_hotspot_slots & (1u << slot))) {
			continue;
		}
		status = peach_wmi_extra_done(&wifi_wmi, slot);
		if (status < 0 && wifi_now(NULL) - pk_hotspot_slot_at[slot] > 5000000) {
			wifi_wmi.extra_tx[slot].state = 0;      /* never answered: a late one has another number than the next */
			status = 1;
		}
		if (status >= 0) {
			pk_hotspot_slots &= ~(1u << slot);
			pk_hotspot_air[status & 3]++;
		}
	}
}

/* every beat of the Wi-Fi thread */
static int
wifi_hotspot(void)
{
	static PeachWmiMgmt frame;
	static uint64_t said_at;
	struct hotspot_config config;
	unsigned asked;
	bool want;
	uint64_t t;
	int err;

	lck_mtx_lock(&pk_hotspot_lock);
	asked = pk_hotspot_asked;
	want = pk_hotspot_want;
	config = pk_hotspot_config;
	lck_mtx_unlock(&pk_hotspot_lock);
	if (pk_hotspot_up && pk_hotspot_pass != pk_awdl_epoch) {
		pk_note("hotspot: the firmware restarted under it");
		wifi_hotspot_forget(EIO, false);
		pk_hotspot_done = asked - 1;            /* once more */
		pk_hotspot_failures++;
	}
	wifi_hotspot_answers();
	if (asked != pk_hotspot_done) {
		if (pk_hotspot_up) {
			wifi_hotspot_forget(0, true);
			if (wifi_wmi.error) {
				return wifi_wmi.error;
			}
		}
		pk_hotspot_done = asked;
		if (!want) {
			pk_hotspot_failures = 0;
			return 0;
		}
		err = pk_hotspot_failures < 3 ? wifi_hotspot_start(&config) : ECANCELED;
		memset_s(&config, sizeof(config), 0, sizeof(config));
		if (err) {
			pk_note("hotspot: NOT STARTED: %d (failures %u)", err, pk_hotspot_failures);
			lck_mtx_lock(&pk_hotspot_lock);
			if (pk_hotspot_asked == asked) {
				pk_hotspot_want = false;
			}
			lck_mtx_unlock(&pk_hotspot_lock);
			pk_hotspot_failures = 0;
			board_hotspot_state(0, err);
			return wifi_wmi.error;
		}
	}
	memset_s(&config, sizeof(config), 0, sizeof(config));
	if (!pk_hotspot_up) {
		return 0;
	}
	for (unsigned n = 0; n < PEACH_WMI_AP_FRAMES && !wifi_wmi.error && peach_wmi_ap_frame(&wifi_wmi, &frame) == 0; n++) {
		hotspot_management(&pk_hotspot, frame.frame, frame.bytes, wifi_now(NULL));
	}
	while (pk_hotspot_keys_count != 0 && !wifi_wmi.error) {
		static uint8_t message[sizeof(pk_hotspot_keys[0].bytes)];
		const unsigned k = pk_hotspot_keys_head, length = pk_hotspot_keys[k].length;

		/* (taken out first: the answer may wait for the firmware, and more arrive meanwhile) */
		memcpy(message, pk_hotspot_keys[k].bytes, length);
		pk_hotspot_keys_head = (k + 1) % PK_HOTSPOT_KEYS;
		pk_hotspot_keys_count--;
		hotspot_eapol(&pk_hotspot, message, length, wifi_now(NULL));
	}
	while (wifi_wmi.ap.lost_count != 0 && !wifi_wmi.error) {
		uint8_t mac[6];

		memcpy(mac, wifi_wmi.ap.lost[--wifi_wmi.ap.lost_count], 6);
		hotspot_lost(&pk_hotspot, mac);
	}
	if (!wifi_wmi.error) {
		hotspot_tick(&pk_hotspot, wifi_now(NULL));
	}
	for (unsigned i = 0; i < HOTSPOT_CLIENTS; i++) {
		if (pk_hotspot.clients[i].phase == HOTSPOT_READY && !(pk_hotspot_told & (1u << i))) {
			pk_hotspot_told |= 1u << i;
			board_hotspot_client(pk_hotspot.clients[i].mac, 1, hotspot_ready_count(&pk_hotspot));
		}
	}
	if (wifi_wmi.error || (err = wifi_hotspot_transmit()) != 0) {
		return wifi_wmi.error ? wifi_wmi.error : err;
	}
	t = wifi_now(NULL);
	if (t - pk_hotspot_since >= 120000000) {
		pk_hotspot_failures = 0;
	}
	if (t - said_at >= 10000000) {
		said_at = t;
		pk_note("hotspot: %u clients; packets from them %llu (refused %llu), to them %llu (acknowledged %llu, lost %llu, nobody's %llu, no "
		    "room %u); frames answered %u, no ACK %u, no room %u; associations refused %u, wrong keys %u",
		    hotspot_ready_count(&pk_hotspot), pk_hotspot_rx, pk_hotspot_rx_refused, pk_hotspot_tx, wifi_tx.ap_acked, wifi_tx.ap_dropped,
		    pk_hotspot_tx_unknown, pk_hotspot_refused, pk_hotspot_air[0], pk_hotspot_air[3], pk_hotspot_air_full + wifi_wmi.ap.dropped,
		    pk_hotspot.refused, pk_hotspot.bad_mic);
	}
	return 0;
}

/* us until the thread looks again while the access point runs, 0: it does not */
static unsigned
wifi_hotspot_beat(void)
{
	return !pk_hotspot_up ? 0 : pk_hotspot_count != 0 || pk_hotspot_now.length != 0 || wifi_tx.ap_in_flight != 0 ? 200 : 1000;
}

static void
wifi_hotspot_init(void)
{
	/* (the boot-arg is hotspot.c's; read here too, for the firmware is told of the access point before en0 is made) */
	if (pk_arg("hotspot", 0) == 0) {
		return;
	}
	peach_wmi_ap_wanted = 1;
	if (peach_wmi_vdevs < PK_HOTSPOT_VDEV + 1) {
		peach_wmi_vdevs = PK_HOTSPOT_VDEV + 1;
	}
	peach_htt_extra_vdevs = 1;
	if (pk_hotspot_q == NULL) {
		pk_hotspot_q = kalloc_data(sizeof(*pk_hotspot_q) * PK_HOTSPOT_Q, Z_WAITOK | Z_ZERO);
	}
	pk_note("hotspot: Personal Hotspot's access point wanted (%s)", pk_hotspot_q != NULL ? "ready" : "NO MEMORY");
}
