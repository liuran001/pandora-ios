/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PEACH_TX_H
#define PEACH_TX_H
#include "PeachSrng.h"

/* (HakiOS 2026-12-08 txq2) 64 -> 256: a fast.com upload had all 64 in flight and 1607 frames refused in 10 s. A power of
 * two (completions find the slot as cookie & (N - 1)); cookie = generation << PEACH_TX_SLOT_BITS | slot, 20 bits. */
/* (12-08 wcd1) 256 -> 512: uploads still had all 256 in flight at times (todo: "Upload TX still fills 256"). */
#define PEACH_TX_BUFFERS 512u
#define PEACH_TX_SLOT_BITS 9u
#define PEACH_TX_BUFFER_BYTES 2048u
#define PEACH_TX_DMA_BYTES (PEACH_TX_BUFFERS * PEACH_TX_BUFFER_BYTES)
typedef struct {
    PeachSrng *ring, *completion;
    PeachHtt *htt;
    PeachMhiDma memory;
    unsigned prepared, started, bound, authorized, lmac, pdev, vdev, peer, ast, hash, qos;
    uint32_t peer_generation;
    unsigned char peer_mac[6];
    unsigned in_flight, next;
    unsigned control_pending, control_done, control_acked;
    uint32_t control_cookie;
    unsigned char owned[PEACH_TX_BUFFERS];      /* 1 the station's packet, 2 the hotspot's */
    unsigned short owner[PEACH_TX_BUFFERS];     /* the peer it went to */
    unsigned ap_in_flight, ap_bank_lmac;        /* (Personal Hotspot); its bank's MAC + 1, 0: no bank yet */
    uint64_t ap_acked, ap_dropped;
    uint32_t cookies[PEACH_TX_BUFFERS];
    uint64_t submitted_at[PEACH_TX_BUFFERS];
    uint64_t submitted, acked, dropped;
    uint32_t last_descriptor[8], last_status;
    int error;
} PeachTx;
int peach_tx_prepare(PeachTx *, PeachSrng rings[PeachSrngKinds], PeachHtt *,
                     PeachMhiDma, unsigned lmac, unsigned pdev);
/* Host SRNGs precede WMI INIT; enable packet TX only after HTT confirms
 * the metadata ABI and the firmware has completed initialization. */
int peach_tx_start(PeachTx *);
/* Binding must use a real HTT peer map after successful association. The
 * caller may authorize only after the required security/key setup succeeds.
 * Unbind needs all outstanding completions; no timeout-based DMA freeing. */
int peach_tx_bind(PeachTx *, unsigned vdev, const unsigned char mac[6]);
int peach_tx_unbind(PeachTx *);
int peach_tx_authorize(PeachTx *, unsigned enabled);
int peach_tx_send(PeachTx *, const void *, size_t, unsigned tid);
/* One retained EAPOL packet, also allowed before ordinary data authorization.
 * Destination/source must match the selected BSS and local station. Completion
 * is a real TQM/FW result; a successful enqueue is not a transmitted handshake. */
int peach_tx_eapol(PeachTx *, const unsigned char local[6], const void *, size_t);
/*
 * (Personal Hotspot) a packet to one of its clients, PEER the radio's map of it, on the MAC (LMAC, PDEV) its access point is on.
 * NOTIFY: a message of the WPA2 handshake (as peach_tx_eapol's). At most PEACH_TX_AP_MOST at once: PeachCeFull.
 */
#define PEACH_TX_AP_MOST 256u
int peach_tx_client(PeachTx *, const PeachHttPeer *, unsigned lmac, unsigned pdev, const void *, size_t, unsigned tid, unsigned notify);
int peach_tx_poll(PeachTx *);
#endif
