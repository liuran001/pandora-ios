/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PEACH_STATION_H
#define PEACH_STATION_H
#include "PeachWmi.h"
#include "PeachRx.h"
#include "PeachTx.h"
#include "PeachSae.h"

enum { PeachStationIdle, PeachStationPeer, PeachStationAuth, PeachStationAssoc,
       PeachStationAwaitKeys, PeachStationOpenAssociated, PeachStationFailed };
enum { PeachStationOpen, PeachStationWpa2Psk };
typedef struct {
    PeachWmi *wmi;
    PeachHtt *htt;
    PeachRx *rx;
    PeachTx *tx;
    unsigned phase, security, sequence, on_air_status, requested_caps;
    uint32_t peer_generation;
    unsigned char bssid[6], rates[12], rsn[28], frame[512];
    unsigned rate_count, rsn_bytes;
    PeachWmiMgmt received;
    PeachWmiAssociation association;
    int error;
    /* (HakiOS 2026-12-06) block-ack: the last ADDBA request waiting for its answer, and what came of them */
    unsigned ba_pending, ba_token, ba_params, ba_timeout, ba_ssn;
    unsigned ba_requests, ba_answered, ba_declined, ba_failed, ba_busy, ba_delba;
    unsigned ba_last_tid, ba_last_window, ba_last_status;
    int ba_last_error;
    unsigned ba_window[8], ba_off;
    /* (wifi_sae) WPA3: this network's (akm 8, not WPA2's 2); its keys are in and its management frames protected (pmf); our packet number
     * for those, the access point's key and number for its broadcast ones; what SA Query has to answer and has asked */
    unsigned akm, sae_status, pmf, igtk_id, igtk_there;
    uint64_t mgmt_pn, igtk_pn, sa_deadline, sa_next;
    unsigned char igtk[16];
    unsigned sa_answer, sa_asking, sa_answered, sa_asked, sa_reason, pmf_forged;
    uint16_t sa_answer_id, sa_id;
    PeachSae sae;
} PeachStation;

/* (HakiOS 2026-12-06) 1: answer the AP's ADDBA requests (boot-arg nw_pk_ba, default 1); peach_station_ba_max: the
 * largest window offered (HT: 64). The pool: fresh REO descriptor storage, 512 B per use, set by the caller. */
extern unsigned peach_station_ba_enable, peach_station_ba_max, peach_station_ba_ssn;
/* Block-ack for TID taken back: DELBA to the AP, the original non-BA queue again. Top loop only. */
int peach_station_block_ack_off(PeachStation *, unsigned tid);
extern PeachMhiDma peach_station_ba_pool;
extern unsigned peach_station_ba_pool_used;
/* Answers one waiting ADDBA request: ADDBA response on air, then the TID's queue with the agreed window. Sends WMI
 * commands and waits for them: call it ONLY from the worker's top loop, never from protocol progress. */
int peach_station_block_ack(PeachStation *);

/* (HakiOS 2026-12-06) 1: offer HT20 one stream when the AP has HT and WMM (boot-arg nw_pk_ht, default 1) */
extern unsigned peach_station_ht_enable, peach_station_nss, peach_station_he_enable;
int peach_station_init(PeachStation *, PeachWmi *, PeachHtt *, PeachRx *, PeachTx *);
/* Selection-time compatibility check; does not mutate station/hardware state. */
int peach_station_candidate(const PeachWmiBss *, unsigned security);
/* Explicit BSS selection by the future network control path. Open-system
 * 802.11 auth + real association response, legacy 20MHz and optional WMM.
 * WPA2 supports PSK/CCMP selection and stops in AwaitKeys; no ordinary data
 * authorization, key installation, NIC or address acquisition is implied.
 * Hidden SSIDs, enterprise and WPA1 are unsupported. (wifi_sae) A network that
 * takes WPA3 alone is joined with SAE and protected management frames when
 * peach_station_password() was given one; WPA2 is taken wherever it is offered. */
int peach_station_associate(PeachStation *, unsigned bss_index, unsigned security);
/* (wifi_sae=1) the password for a WPA3 network, kept until it is given none; 0 bytes: none, and such a network is no candidate */
extern unsigned peach_station_sae_enable;
void peach_station_password(const void *password, size_t bytes);
/* SA Query, both ways. It sends and waits: the worker's top loop only, whenever peach_station_sa_due() */
unsigned peach_station_sa_due(PeachStation *);
int peach_station_sa_query(PeachStation *);
/* Single worker; called by protocol progress, never recursively polls HTC.
 * Unmap/deauth/regulatory changes revoke TX and propagate failure. */
int peach_station_poll(PeachStation *);
/* Recover an unsuccessful pre-key association. Refuses installed keys,
 * transport errors or ambiguous completions; never reuses old REO queues. */
int peach_station_recover_unkeyed(PeachStation *);
#endif
