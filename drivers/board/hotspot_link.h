/*
 * Personal Hotspot (boot-arg hotspot): who says what to whom.
 *
 *   wifid -> en0's Apple80211 side (apple80211.c): HOST_AP_MODE (25) starts and stops the access point; it hears events 8 (the
 *            access point runs or not), 12 and 13 (a client came or left), and reads OP_MODE (15);
 *   apple80211.c -> hotspot.c: what was asked, as a struct hotspot_config;
 *   hotspot.c <-> the radio (pk_hotspot.h, on the Wi-Fi thread);
 *   ap1, the interface hotspot.c makes at boot: wifid opens it by name, misd puts it into its bridge (bridge100) beside its own
 *            address, DHCP server and NAT. What the clients send comes in on it, what it is given goes to them.
 *
 * Without the boot-arg nothing here is made and en0 does not say it can be an access point.
 */
#ifndef BOARD_HOTSPOT_LINK_H
#define BOARD_HOTSPOT_LINK_H

#include <stddef.h>
#include <stdint.h>
#include "hotspot_core.h"

#define BOARD_HOTSPOT_NAME      "ap"
#define BOARD_HOTSPOT_UNIT      1

/* ---- net.c, apple80211.c -> hotspot.c ---- */
void board_hotspot_init(const uint8_t station_mac[6]);          /* once en0 exists */
int board_hotspot_capable(void);
/* CONFIG's address, streams and most are filled in here; PASSPHRASE instead of its key, or NULL. 0: asked, event 8 follows */
int board_hotspot_ask(struct hotspot_config *config, const uint8_t *passphrase, size_t length);
int board_hotspot_off(void);
int board_hotspot_running(void);

/* ---- hotspot.c -> apple80211.c ---- */
void hakios_apple80211_hotspot_state(void);                      /* event 8 */
void hakios_apple80211_hotspot_client(const uint8_t mac[6], int arrived, unsigned count);        /* events 12 and 13 */

/* ---- hotspot.c -> the radio: these only leave word, and never wait ---- */
int pk_hotspot_ask(const struct hotspot_config *config);        /* NULL: off */
int pk_hotspot_send(const void *packet, size_t length);         /* an Ethernet packet for the clients. 0, or ENOBUFS, ENETDOWN */

/* ---- the radio (on the Wi-Fi thread, holding none of its locks) -> hotspot.c ---- */
void board_hotspot_state(int running, int error);
void board_hotspot_client(const uint8_t mac[6], int arrived, unsigned count);
void board_hotspot_input(const void *packet, size_t length);

#endif
