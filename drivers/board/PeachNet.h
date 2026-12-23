/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PEACH_NET_H
#define PEACH_NET_H
#include "PeachControl.h"
#include "PeachStation.h"
typedef struct {
    unsigned action;
    PeachControlJoinData join;
    unsigned passphrase_bytes;
    unsigned char passphrase[63];
    /* (HakiOS, wifi_scan_fast) a scan: 0 every channel, forgetting what was heard; 1 of these channels alone (none: every one) */
    unsigned scan_fast, scan_active, scan_count, scan_ssid_bytes;
    uint16_t scan_frequencies[64];
    unsigned char scan_ssid[32];
} PeachNetRequest;
typedef struct {
    unsigned state, result, security, powered;
    int error;
    uint32_t country;
    PeachWmiBss current;
} PeachNetInfo;
int peach_net_init(void);
int peach_net_request(const PeachNetRequest *);
int peach_net_take_request(PeachNetRequest *);
void peach_net_status(const PeachWmi *, unsigned state, int error);
void peach_net_selection(const PeachWmiBss *, unsigned security);
void peach_net_info(PeachNetInfo *);
int peach_net_bss(unsigned index, PeachWmiBss *);
unsigned peach_net_channels(PeachWmiScanChannel *, unsigned capacity);
int peach_net_attach(const unsigned char mac[6]);
void peach_net_link(unsigned up);
void peach_net_leave(void);
int peach_net_transmit(PeachTx *);
void peach_net_receive(const void *, size_t);
void peach_net_stop(int error);
/* Keep the registered interface and administrative radio state during a
 * real firmware restart. Link/data stay down until a fresh manual join. */
void peach_net_recovering(int error);
#endif
