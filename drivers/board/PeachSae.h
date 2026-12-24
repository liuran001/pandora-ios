/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PEACH_SAE_H
#define PEACH_SAE_H
#include <stddef.h>
#include <stdint.h>
/*
 * (2026-12-24, boot-arg wifi_sae=1; never run on a phone) WPA3 Personal: SAE's exchange (IEEE 802.11-2020 12.4) for group 19, NIST P-256,
 * with the password element found by "hunting and pecking", and the key derivations and signatures that come with it: KDF-SHA-256 for the
 * four-way handshake, AES-128-CMAC for its messages and for the access point's broadcast management frames.
 *
 * Not here: the hash-to-element way (an access point that takes nothing else says so in its rates and is refused), other groups, SAE-PK,
 * password identifiers.
 */
#define PEACH_SAE_GROUP         19u
#define PEACH_SAE_COMMIT        96u     /* a scalar and an element, as a commit message carries them */
#define PEACH_SAE_CONFIRM       32u

typedef struct {
    uint64_t pwe[2][4], secret[4];      /* the password's element (Montgomery's form), rand */
    unsigned char own[PEACH_SAE_COMMIT], peer[PEACH_SAE_COMMIT];
    unsigned char kck[32], pmk[32];
    unsigned ready;                     /* 1: own[] is made; 2: the keys are */
} PeachSae;

/* All four: 0, or -1 (an element that is none, a signature that is not theirs, no password element in 200 tries). */
int peach_sae_begin(PeachSae *, const unsigned char own_mac[6], const unsigned char peer_mac[6], const void *password, size_t bytes);
/* (begin() with the two secrets given: the test's vectors) */
int peach_sae_begin_with(PeachSae *, const unsigned char own_mac[6], const unsigned char peer_mac[6], const void *password, size_t bytes,
                         const unsigned char rand[32], const unsigned char mask[32]);
int peach_sae_commit(PeachSae *, const unsigned char peer[PEACH_SAE_COMMIT]);
void peach_sae_sign(const PeachSae *, unsigned count, unsigned char confirm[PEACH_SAE_CONFIRM]);
int peach_sae_verify(const PeachSae *, unsigned count, const unsigned char confirm[PEACH_SAE_CONFIRM]);
void peach_sae_clear(PeachSae *);

/* KDF-SHA-256-(8 x out_bytes) of 12.7.1.7.2, at most 64 bytes */
void peach_kdf_sha256(const unsigned char *key, size_t key_bytes, const char *label, const void *context, size_t context_bytes,
                      unsigned char *out, size_t out_bytes);
/* AES-128-CMAC of two pieces one after the other. 0: made */
int peach_cmac(const unsigned char key[16], const void *a, size_t a_bytes, const void *b, size_t b_bytes, unsigned char mac[16]);
#endif
