/*
 * ap1, the interface of Personal Hotspot's access point, and what was asked of it (hotspot_link.h). iOS does the rest itself:
 * wifid starts the access point, misd bridges ap1 to its own network, hands out addresses and does the NAT to cellular.
 */
#include <kern/locks.h>
#include <kern/thread_call.h>            /* (net/pktsched wants it and does not say so) */
#include <libkern/crypto/aes.h>
#include <libkern/crypto/sha1.h>
#include <libkern/libkern.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/if_var.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/net.h>
#include "hotspot_link.h"
#include "log.h"

#define SAY(...) hakios_say("hotspot: " __VA_ARGS__)

#define SIOCSA80211     0x802869c8u     /* apple80211.c */
#define SIOCGA80211     0xc02869c9u

extern errno_t hakios_apple80211_ioctl(u_long command, void *data);
extern int peach_rsn_pmk(const void *passphrase, size_t bytes, const void *ssid, size_t ssid_bytes, unsigned char pmk[32]);

static LCK_GRP_DECLARE(hotspot_group, "hakios-hotspot");
static LCK_MTX_DECLARE(hotspot_lock, &hotspot_group);
/*
 * hotspot=1: Personal Hotspot's access point may be started (Settings' own page, through wifid): the interface ap1, and en0 says
 * it can. 2: the same without 802.11n, if clients connect and get no data. 0 (the default): nothing of it is there. The part for
 * misd (libhakios-misd) looks at kern.hakios.hotspot, which is this number.
 */
static unsigned hotspot_wanted;
static ifnet_t hotspot_if;
static uint8_t hotspot_mac[6];
static int hotspot_running;
static uint64_t hotspot_in, hotspot_out, hotspot_lost_out;

SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, hotspot, CTLFLAG_RD | CTLFLAG_LOCKED, &hotspot_wanted, 0, "boot-arg hotspot");
SYSCTL_INT(_kern_hakios, OID_AUTO, hotspot_running, CTLFLAG_RD | CTLFLAG_LOCKED, &hotspot_running, 0,
    "1: the access point is on the air");

/* ---- the cryptography hotspot_core.c asks for ---- */

void
hotspot_hmac_sha1(const uint8_t *key, size_t key_length, const uint8_t *data, size_t length, uint8_t out[20])
{
	uint8_t pad[64] = { 0 };
	SHA1_CTX context;

	/* (its keys are 16 and 32 bytes) */
	memcpy(pad, key, MIN(key_length, sizeof(pad)));
	for (unsigned i = 0; i < sizeof(pad); i++) {
		pad[i] ^= 0x36;
	}
	SHA1Init(&context);
	SHA1Update(&context, pad, sizeof(pad));
	SHA1Update(&context, data, length);
	SHA1Final(out, &context);
	for (unsigned i = 0; i < sizeof(pad); i++) {
		pad[i] ^= 0x36 ^ 0x5c;
	}
	SHA1Init(&context);
	SHA1Update(&context, pad, sizeof(pad));
	SHA1Update(&context, out, 20);
	SHA1Final(out, &context);
	memset_s(&context, sizeof(context), 0, sizeof(context));
	memset_s(pad, sizeof(pad), 0, sizeof(pad));
}

void
hotspot_aes128(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	aes_encrypt_ctx context;

	(void)aes_encrypt_key128(key, &context);
	(void)aes_encrypt(in, out, &context);
	memset_s(&context, sizeof(context), 0, sizeof(context));
}

/* ---- ap1 ---- */

static errno_t
hotspot_output(ifnet_t ifp, mbuf_t m)
{
	static uint8_t packet[HAKIOS_NET_FRAME_MAX];            /* under hotspot_lock */
	const size_t length = mbuf_pkthdr_len(m);
	int error = EMSGSIZE;

	bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);
	lck_mtx_lock(&hotspot_lock);
	if (!hotspot_running) {
		error = ENETDOWN;
	} else if (length >= ETHER_HDR_LEN && length <= sizeof(packet) && mbuf_copydata(m, 0, length, packet) == 0) {
		error = pk_hotspot_send(packet, length);
	}
	if (error == 0) {
		hotspot_out++;
	} else {
		hotspot_lost_out++;
	}
	lck_mtx_unlock(&hotspot_lock);
	(void)ifnet_stat_increment_out(ifp, error == 0, error == 0 ? (uint32_t)length : 0, error != 0);
	mbuf_freem(m);
	return 0;
}

static errno_t
hotspot_ioctl(ifnet_t ifp, u_long command, void *data)
{
	switch (command) {
	case SIOCGA80211:
	case SIOCSA80211:
		/* wifid opens ap1 as a radio of its own; what it asks here is the one radio's */
		return hakios_apple80211_ioctl(command, data);
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		static const int media[] = { IFM_IEEE80211 | IFM_AUTO };
		struct ifmediareq *m = data;
		user_addr_t list = command == SIOCGIFMEDIA64 ? ((struct ifmediareq64 *)data)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)data)->ifmu_ulist);

		m->ifm_current = m->ifm_active = media[0];
		m->ifm_mask = 0;
		m->ifm_status = IFM_AVALID | (hotspot_running ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && m->ifm_count > 0 && copyout(media, list, sizeof(media)) != 0) {
			return EFAULT;
		}
		m->ifm_count = 1;
		return 0;
	}
	case SIOCSIFMTU: {
		const int mtu = ((const struct ifreq *)data)->ifr_mtu;

		return mtu < IF_MINMTU || mtu > ETHERMTU ? EINVAL : ifnet_set_mtu(ifp, (uint32_t)mtu);
	}
	case SIOCGIFDEVMTU: {
		struct ifreq *request = data;

		request->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
		request->ifr_devmtu.ifdm_max = ETHERMTU;
		request->ifr_devmtu.ifdm_min = IF_MINMTU;
		return 0;
	}
	case SIOCSIFFLAGS:
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		return 0;
	case SIOCSIFADDR:
		ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
		return 0;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
	case SIOCSIFMEDIA:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
hotspot_detached(ifnet_t ifp)
{
	ifnet_release(ifp);
}

static void
hotspot_link(uint32_t code)
{
	_Alignas(struct kern_event_msg) char message[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)] = { 0 };
	struct kern_event_msg *header = (struct kern_event_msg *)message;
	struct net_event_data *about = (struct net_event_data *)(header + 1);

	header->total_size = sizeof(message);
	header->vendor_code = KEV_VENDOR_APPLE;
	header->kev_class = KEV_NETWORK_CLASS;
	header->kev_subclass = KEV_DL_SUBCLASS;
	header->event_code = code;
	about->if_family = ifnet_family(hotspot_if);
	about->if_unit = BOARD_HOTSPOT_UNIT;
	strlcpy(about->if_name, BOARD_HOTSPOT_NAME, sizeof(about->if_name));
	ifnet_event(hotspot_if, header);
}

void
board_hotspot_init(const uint8_t station_mac[6])
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-ap1",
		.uniqueid_len = 10,
		.name = BOARD_HOTSPOT_NAME,
		.unit = BOARD_HOTSPOT_UNIT,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = IFNET_SUBFAMILY_WIFI,
		.type = IFT_ETHER,
		.output = hotspot_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = hotspot_ioctl,
		.detach = hotspot_detached,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	ifnet_t ifp = NULL;
	errno_t error;

	if (hotspot_if != NULL) {
		return;
	}
	if (!PE_parse_boot_argn("hotspot", &hotspot_wanted, sizeof(hotspot_wanted)) || hotspot_wanted == 0) {
		hotspot_wanted = 0;
		return;
	}
	/* the station's address, locally administered, and not the one awdl0 starts with */
	memcpy(hotspot_mac, station_mac, sizeof(hotspot_mac));
	hotspot_mac[0] = (uint8_t)((hotspot_mac[0] | 0x02u) & ~0x01u);
	hotspot_mac[5] ^= 0x01u;
	error = ifnet_allocate_extended(&init, &ifp);
	if (error != 0 || ifp == NULL) {
		SAY("ap1 cannot be made (%d)\n", error);
		return;
	}
	ifnet_set_mtu(ifp, ETHERMTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	ifnet_set_baudrate(ifp, 54000000ull);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_offload(ifp, 0);
	error = ifnet_attach(ifp, NULL);
	if (error != 0) {
		SAY("ap1 cannot be attached (%d)\n", error);
		ifnet_release(ifp);
		return;
	}
	ifnet_set_lladdr(ifp, hotspot_mac, ETHER_ADDR_LEN);
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	hotspot_if = ifp;
	hotspot_link(KEV_DL_LINK_OFF);
	SAY("ap1 made (hotspot=%u): wifid may start the access point\n", hotspot_wanted);
}

int
board_hotspot_capable(void)
{
	return hotspot_if != NULL;
}

int
board_hotspot_running(void)
{
	return hotspot_running;
}

/* ---- what Darwin asks ---- */

int
board_hotspot_ask(struct hotspot_config *config, const uint8_t *passphrase, size_t length)
{
	if (hotspot_if == NULL) {
		return EOPNOTSUPP;
	}
	memcpy(config->mac, hotspot_mac, sizeof(config->mac));
	config->most = HOTSPOT_CLIENTS;
	config->ht = hotspot_wanted != 2;
	if (passphrase != NULL && peach_rsn_pmk(passphrase, length, config->ssid, config->ssid_length, config->pmk) != 0) {
		return EINVAL;
	}
	/* (neither the name nor the key is for the log) */
	SAY("asked for on %u MHz, %s%s\n", config->frequency, config->secured ? "WPA2" : "OPEN", config->hidden ? ", hidden" : "");
	return pk_hotspot_ask(config);
}

int
board_hotspot_off(void)
{
	if (hotspot_if == NULL) {
		return EOPNOTSUPP;
	}
	if (hotspot_running) {
		SAY("asked off; %llu packets from the clients, %llu to them, %llu lost\n", hotspot_in, hotspot_out, hotspot_lost_out);
	}
	return pk_hotspot_ask(NULL);
}

/* ---- the radio ---- */

void
board_hotspot_state(int running, int error)
{
	int was;

	if (hotspot_if == NULL) {
		return;
	}
	lck_mtx_lock(&hotspot_lock);
	was = hotspot_running;
	hotspot_running = running;
	if (running && !was) {
		hotspot_in = hotspot_out = hotspot_lost_out = 0;
	}
	lck_mtx_unlock(&hotspot_lock);
	SAY("the access point %s (%d)\n", running ? "RUNS" : error ? "did not start or stopped" : "is off", error);
	if (running != was) {
		hotspot_link(running ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF);
	}
	hakios_apple80211_hotspot_state();
}

void
board_hotspot_client(const uint8_t mac[6], int arrived, unsigned count)
{
	SAY("a client %s; %u now\n", arrived ? "is connected" : "is gone", count);
	hakios_apple80211_hotspot_client(mac, arrived, count);
}

void
board_hotspot_input(const void *packet, size_t length)
{
	struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = (uint32_t)length };
	unsigned chunks = 1;
	mbuf_t m = NULL;
	char *header;

	if (hotspot_if == NULL || length < ETHER_HDR_LEN || length > HAKIOS_NET_FRAME_MAX ||
	    mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &m) != 0) {
		return;
	}
	if (mbuf_copyback(m, 0, length, packet, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		return;
	}
	header = mbuf_data(m);
	mbuf_pkthdr_setrcvif(m, hotspot_if);
	mbuf_pkthdr_setheader(m, header);
	mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
	mbuf_setdata(m, header + ETHER_HDR_LEN, length - ETHER_HDR_LEN);
	bpf_tap_in(hotspot_if, DLT_EN10MB, m, header, ETHER_HDR_LEN);
	hotspot_in++;
	ifnet_input(hotspot_if, m, &stats);
}
