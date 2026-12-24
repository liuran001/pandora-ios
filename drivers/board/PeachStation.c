/* SPDX-License-Identifier: GPL-2.0-only */
/* 802.11 legacy STA MLME over Peach WMI management TX/RX. No synthetic
 * responses or autonomous network choice. Firmware wire format is handled
 * by PeachWmi; association here requires actual AP response bytes. */
#include "PeachStation.h"
#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <string.h>
#endif
static unsigned u16(const unsigned char *p) { return p[0] | (unsigned)p[1] << 8; }
static unsigned p16_get(const unsigned char *p) { return u16(p); }
static void p16(unsigned char *p, unsigned v) { p[0] = v; p[1] = v >> 8; }
static int fail(PeachStation *s, int error)
{
    (void)peach_tx_authorize(s->tx, 0);
    s->phase = PeachStationFailed;
    return s->error = error;
}
#define STRY(s, expr) do { int err_ = (expr); if (err_) return fail((s), err_); } while (0)
static uint64_t now(PeachStation *s) { return s->wmi->htc->ops.now_us(s->wmi->htc->ops.context); }
static void sleep_ms(PeachStation *s) { s->wmi->htc->ops.sleep_us(s->wmi->htc->ops.context, 1000); }
static int progress(PeachStation *s)
{
    int err = peach_htc_poll(s->wmi->htc);
    if (!err) err = s->wmi->error ? s->wmi->error : s->htt->error;
    return err;
}
static int rate_add(unsigned char rates[12], unsigned *count, unsigned value, unsigned frequency)
{
    static const unsigned char supported[] = {2,4,11,22,12,18,24,36,48,72,96,108};
    unsigned found = 0, rate = value & 127;
    for (unsigned i = frequency < 2500 ? 0 : 4; i < sizeof(supported); i++)
        if (rate == supported[i]) found = 1;
    if (!found) return value & 128 ? PeachMhiInvalid : 0;
    for (unsigned i = 0; i < *count; i++)
        if ((rates[i] & 127) == rate) return PeachCeProtocol;
    if (*count == 12) return PeachCeProtocol;
    rates[(*count)++] = value;
    return 0;
}
static int rates_from_ies(const unsigned char *p, size_t n, unsigned frequency,
                          unsigned char rates[12], unsigned *count)
{
    unsigned seen = 0; *count = 0;
    while (n) {
        if (n < 2 || p[1] > n - 2) return PeachCeProtocol;
        unsigned tag = p[0], len = p[1];
        if (tag == 1 || tag == 50) {
            unsigned bit = tag == 1 ? 1 : 2;
            if ((seen & bit) || !len || (tag == 1 && len > 8)) return PeachCeProtocol;
            seen |= bit;
            for (unsigned i = 0; i < len; i++) {
                int err = rate_add(rates, count, p[2 + i], frequency);
                if (err) return err;
            }
        }
        p += 2 + len; n -= 2 + len;
    }
    return (seen & 1) && *count ? 0 : PeachMhiInvalid;
}
static int suite(const unsigned char *p, unsigned type)
{ return !p[0] && p[1] == 15 && p[2] == 172 && p[3] == type; }
/* akm: 2 WPA2 with a passphrase, 8 WPA3 (SAE), which goes with protected management frames */
static int rsn_supported(const unsigned char *p, size_t n, unsigned akm)
{
    if (n < 8 || u16(p) != 1 || !suite(p + 2, 4)) return 0;
    p += 6; n -= 6;
    for (unsigned list = 0; list < 2; list++) {
        if (n < 2) return 0;
        unsigned count = u16(p), found = 0;
        p += 2; n -= 2;
        if (!count || count > n / 4) return 0;
        for (unsigned i = 0; i < count; i++) if (suite(p + 4 * i, list ? akm : 4)) found = 1;
        if (!found) return 0;
        p += count * 4; n -= count * 4;
    }
    if (!n) return akm == 2; /* omitted RSN capabilities = zero */
    if (n < 2 || (akm == 2 ? (u16(p) & 0x40) != 0 : !(u16(p) & 0x80))) return 0; /* with WPA2 no required PMF */
    p += 2; n -= 2;
    if (!n) return 1;
    if (n < 2) return 0;
    unsigned count = u16(p); p += 2; n -= 2;
    if (count > n / 16) return 0;
    p += count * 16; n -= count * 16;
    return !n || (n == 4 && suite(p, 6));
}
unsigned peach_station_sae_enable;
static unsigned char password[63];
static unsigned password_bytes;
void peach_station_password(const void *p, size_t bytes)
{
    volatile unsigned char *v = password;
    for (unsigned i = 0; i < sizeof(password); i++) v[i] = 0;
    password_bytes = p && bytes <= sizeof(password) ? (unsigned)bytes : 0;
    if (password_bytes) memcpy(password, p, bytes);
}
/* akm: which of the network's kinds is used, 0 for an open one */
static int bss_security(unsigned security, const PeachWmiBss *b, unsigned *akm)
{
    *akm = 0;
    const unsigned char *rsn = NULL; unsigned bytes = 0;
    for (size_t off = 0; off < b->ie_bytes;) {
        if (b->ie_bytes - off < 2 || b->ies[off + 1] > b->ie_bytes - off - 2)
            return PeachCeProtocol;
        unsigned n = b->ies[off + 1];
        if (b->ies[off] == 48) {
            if (rsn) return PeachCeProtocol;
            rsn = b->ies + off + 2; bytes = n;
        }
        off += 2 + n;
    }
    if (security == PeachStationOpen)
        return (b->capability & 16) || rsn ? PeachMhiInvalid : 0;
    if (!(b->capability & 16) || !rsn) return PeachMhiInvalid;
    *akm = rsn_supported(rsn, bytes, 2) ? 2 : peach_station_sae_enable && password_bytes && rsn_supported(rsn, bytes, 8) ? 8 : 0;
    return *akm ? 0 : PeachMhiInvalid;
}
int peach_station_candidate(const PeachWmiBss *b, unsigned security)
{
    if (!b || security > PeachStationWpa2Psk || !b->ssid_bytes || b->ssid_bytes > 32 ||
        b->ies_truncated || !b->beacon_interval || !b->dtim_period || (b->capability & 3) != 1 ||
        (b->frequency >= 2500 && (b->frequency < 4900 || b->frequency >= 5925)))
        return PeachMhiInvalid;
    unsigned char rates[12]; unsigned count, akm;
    int err = bss_security(security, b, &akm);
    return err ? err : rates_from_ies(b->ies, b->ie_bytes, b->frequency, rates, &count);
}
int peach_station_init(PeachStation *s, PeachWmi *w, PeachHtt *h, PeachRx *r, PeachTx *t)
{
    if (!s || !w || !h || !r || !t || !w->ready || !h->confirmed || !r->started || !t->started)
        return PeachMhiInvalid;
    memset(s, 0, sizeof(*s)); s->wmi = w; s->htt = h; s->rx = r; s->tx = t;
    return 0;
}
static int mapping_live(PeachStation *s)
{
    const PeachHttPeer *p = peach_htt_peer(s->htt, 0, s->bssid);
    return p && p->generation == s->peer_generation;
}
static int wait_peer(PeachStation *s)
{
    uint64_t end = now(s) + 10000000;
    for (;;) {
        const PeachHttPeer *p = peach_htt_peer(s->htt, 0, s->bssid);
        if (p) {
            if (!p->ast_valid || !p->hash_valid) return PeachMhiInvalid;
            s->peer_generation = p->generation; return 0;
        }
        STRY(s, progress(s));
        if (now(s) >= end) return PeachMhiTimeout;
        sleep_ms(s);
    }
}
static void header(PeachStation *s, unsigned subtype)
{
    memset(s->frame, 0, sizeof(s->frame)); s->frame[0] = subtype;
    memcpy(s->frame + 4, s->bssid, 6); memcpy(s->frame + 10, s->wmi->mac, 6);
    memcpy(s->frame + 16, s->bssid, 6);
    p16(s->frame + 22, (s->sequence++ & 4095) << 4);
}
static int response_timeout(PeachStation *s, unsigned subtype, size_t minimum, uint64_t timeout_us)
{
    uint64_t end = now(s) + timeout_us;
    for (;;) {
        int err = peach_wmi_mgmt_rx(s->wmi, &s->received);
        if (!err) {
            const unsigned char *p = s->received.frame;
            unsigned got = p[0] & 0xfc;
            if (got == 0xc0 || got == 0xa0) {
                s->on_air_status = s->received.bytes >= 26 ? u16(p + 24) : 0xffff;
                return PeachMhiDeviceError;
            }
            if (got == subtype) {
                if (s->received.bytes < minimum || memcmp(p + 4, s->wmi->mac, 6) ||
                    (u16(p + 22) & 15) || (u16(p) & 0x0400)) return PeachCeProtocol;
                return 0;
            }
        } else if (err != PeachWmiNoFrame) return err;
        STRY(s, progress(s));
        if (!mapping_live(s)) return PeachMhiDeviceError;
        if (now(s) >= end) return PeachMhiTimeout;
        sleep_ms(s);
    }
}
static int response(PeachStation *s, unsigned subtype, size_t minimum)
{
    return response_timeout(s, subtype, minimum, 1000000);
}
static int authenticate(PeachStation *s)
{
    for (unsigned attempt = 0; attempt < 8; attempt++) {
        header(s, 0xb0); p16(s->frame + 26, 1); /* open-system alg 0, transaction 1 */
        int tx_err = peach_wmi_mgmt_tx(s->wmi, s->frame, 30);
        if (tx_err && tx_err != PeachMhiDeviceError) return tx_err;
        /* An AP response can arrive even when the host misses TX ACK, but retry faster after NO_ACK. */
        int err = response_timeout(s, 0xb0, 30, tx_err ? 150000 : 400000);
        if (err == PeachMhiTimeout && attempt < 7) continue;
        if (err) return err;
        const unsigned char *p = s->received.frame;
        if (u16(p + 24) || u16(p + 26) != 2) return PeachCeProtocol;
        s->on_air_status = u16(p + 28);
        return s->on_air_status ? PeachMhiDeviceError : 0;
    }
    return PeachMhiTimeout;
}
/* (wifi_sae) the next message of SAE's of this number (1 commit, 2 confirm); the ones sent again meanwhile are passed over */
static int sae_wait(PeachStation *s, unsigned number, uint64_t timeout_us)
{
    uint64_t end = now(s) + timeout_us;
    for (;;) {
        uint64_t at = now(s);
        int err = response_timeout(s, 0xb0, 30, at < end ? end - at : 0);
        if (err) return err;
        const unsigned char *p = s->received.frame;
        if (u16(p + 24) == 3 && u16(p + 26) == number) { s->on_air_status = u16(p + 28); return 0; }
    }
}
/*
 * SAE: our commit and theirs, our confirm and theirs. An access point under load wants its token back in a second commit (status 76).
 * A wrong password shows in the confirm alone: theirs does not verify, or it says 15, or nothing any more.
 */
static int sae_authenticate(PeachStation *s)
{
    unsigned char token[256], sent = 0;
    unsigned token_bytes = 0, tokens = 0;
    int err = peach_sae_begin(&s->sae, s->wmi->mac, s->bssid, password, password_bytes);
    if (err) return PeachMhiInvalid;
    for (;;) {
        if (sent++ == 5) return PeachMhiTimeout;
        header(s, 0xb0); p16(s->frame + 24, 3); p16(s->frame + 26, 1); p16(s->frame + 30, PEACH_SAE_GROUP);
        memcpy(s->frame + 32, token, token_bytes);
        memcpy(s->frame + 32 + token_bytes, s->sae.own, PEACH_SAE_COMMIT);
        err = peach_wmi_mgmt_tx(s->wmi, s->frame, 32 + token_bytes + PEACH_SAE_COMMIT);
        if (err && err != PeachMhiDeviceError) return err;
        err = sae_wait(s, 1, 1000000);
        if (err == PeachMhiTimeout) continue;
        if (err) return err;
        const unsigned char *p = s->received.frame;
        unsigned bytes = s->received.bytes;
        if (s->on_air_status == 76 && bytes > 32 && bytes - 32 <= sizeof(token) && tokens++ < 3 && u16(p + 30) == PEACH_SAE_GROUP) {
            token_bytes = bytes - 32; memcpy(token, p + 32, token_bytes); sent = 0; continue;
        }
        if (s->on_air_status) return PeachMhiDeviceError;
        if (bytes < 32 + PEACH_SAE_COMMIT || u16(p + 30) != PEACH_SAE_GROUP || peach_sae_commit(&s->sae, p + 32)) return PeachCeProtocol;
        break;
    }
    s->sae_status = 1;                  /* (from here on a failure is the password's) */
    for (unsigned count = 1; count <= 4; count++) {
        header(s, 0xb0); p16(s->frame + 24, 3); p16(s->frame + 26, 2); p16(s->frame + 30, count);
        peach_sae_sign(&s->sae, count, s->frame + 32);
        err = peach_wmi_mgmt_tx(s->wmi, s->frame, 32 + PEACH_SAE_CONFIRM);
        if (err && err != PeachMhiDeviceError) return err;
        err = sae_wait(s, 2, 1000000);
        if (err == PeachMhiTimeout) continue;
        if (err) return err;
        if (s->on_air_status) return PeachMhiDeviceError;
        if (s->received.bytes < 32 + PEACH_SAE_CONFIRM ||
            peach_sae_verify(&s->sae, u16(s->received.frame + 30), s->received.frame + 32)) return PeachCeProtocol;
        s->sae_status = 2;
        return 0;
    }
    return PeachMhiTimeout;
}
static unsigned wmm_parameters(const unsigned char *p, size_t bytes)
{
    while (bytes >= 2 && p[1] <= bytes - 2) {
        if (p[0] == 221 && p[1] == 24 &&
            !memcmp(p + 2, "\x00\x50\xf2\x02\x01\x01", 6)) return 1;
        size_t n = p[1] + 2u; p += n; bytes -= n;
    }
    return 0;
}
/*
 * (HakiOS 2026-12-06) HT20, one stream. Ours: SM power save off (3 << 2) and short GI at 20 MHz; A-MPDU up to 64 KiB;
 * MCS 0-7. No LDPC/STBC/40 MHz offered. The AP's element (45) gives its capabilities, A-MPDU factor/density and MCS.
 */
unsigned peach_station_ht_enable = 1;
/* (HakiOS 2026-12-06) spatial streams offered: 2 = MCS 0-15 (both antennas, as Android: peer nss 2, 16 HT rates),
 * 1 = MCS 0-7 (boot-arg nw_pk_nss) */
unsigned peach_station_nss = 2;
enum { HT_OURS = 0x002c, HT_WIDE = 0x0042 };     /* wide: 40 MHz (an 80 MHz channel holds one), short GI there */
static const unsigned char *find_element(const unsigned char *p, size_t n, unsigned tag, unsigned minimum)
{
    while (n >= 2 && p[1] <= n - 2) {
        if (p[0] == tag && p[1] >= minimum) return p;
        size_t k = p[1] + 2u; p += k; n -= k;
    }
    return NULL;
}
static unsigned ht_element(unsigned char *out, unsigned wide)
{
    memset(out, 0, 28);
    out[0] = 45; out[1] = 26; p16(out + 2, HT_OURS | (wide ? HT_WIDE : 0));
    out[4] = 3;                 /* max A-MPDU 2^(13+3)-1, no minimum spacing */
    out[5] = 0xff;              /* RX MCS 0-7 */
    if (peach_station_nss >= 2) out[6] = 0xff;  /* (HakiOS) + MCS 8-15: two streams */
    out[17] = 1;                /* TX MCS set defined, same as RX */
    return 28;
}
/*
 * (HakiOS 2026-12-06) HE (Wi-Fi 6), 20 MHz, as many streams as HT. Ours: MAC caps = trigger-frame MAC padding 16 us
 * only; PHY caps = LDPC in payload (B13), HE SU PPDU with 1x HE-LTF + 0.8 us GI (B14), nominal packet padding 16 us
 * (B78-79); MCS 0-11 per stream. No beamformee, TWT, OFDMA extras, 40 MHz. (Android joins this AP in EHT20 mode;
 * HE first.) Boot-arg nw_pk_he (default 1).
 */
unsigned peach_station_he_enable = 1;
static const unsigned char *find_ext(const unsigned char *p, size_t n, unsigned ext, unsigned minimum)
{
    while (n >= 2 && p[1] <= n - 2) {
        if (p[0] == 255 && p[1] >= 1 + minimum && p[2] == ext) return p;
        size_t k = p[1] + 2u; p += k; n -= k;
    }
    return NULL;
}
static unsigned he_our_mcs(void) { return peach_station_nss >= 2 ? 0xfffau : 0xfffeu; }
static unsigned he_element(unsigned char *out, unsigned wide)
{
    memset(out, 0, 24);
    out[0] = 255; out[1] = 22; out[2] = 35;
    out[3 + 1] = 2u << 2;              /* MAC B10-11: trigger frame MAC padding 16 us */
    if (wide) out[9 + 0] = 0x04;       /* PHY B2: 40 and 80 MHz in 5 GHz */
    out[9 + 1] = 0x20 | 0x40;          /* PHY B13 LDPC, B14 1x HE-LTF 0.8 us GI */
    out[9 + 9] = 2u << 6;              /* PHY B78-79: nominal packet padding 16 us */
    p16(out + 20, he_our_mcs()); p16(out + 22, he_our_mcs());
    return 24;
}
static unsigned he_mcs_meet(unsigned theirs, unsigned ours)
{
    unsigned out = 0;
    for (unsigned ss = 0; ss < 8; ss++) {
        unsigned a = (theirs >> (ss * 2)) & 3, b = (ours >> (ss * 2)) & 3;
        out |= (a == 3 || b == 3 ? 3u : a < b ? a : b) << (ss * 2);
    }
    return out;
}
static void he_negotiate(PeachWmiAssociation *a, const unsigned char *he, const unsigned char *op)
{
    unsigned len = he[1] + 2u;               /* whole element */
    const unsigned char *mac = he + 3, *phy = he + 9;
    if (len < 24) return;
    unsigned maps = 4 + ((phy[0] & 0x08) ? 4u : 0) + ((phy[0] & 0x10) ? 4u : 0);
    if (20 + maps > len) return;
    memcpy(a->he_mac, mac, 6); memcpy(a->he_phy, phy, 11);
    a->he_rx_mcs = he_mcs_meet(p16_get(he + 20), he_our_mcs());
    a->he_tx_mcs = he_mcs_meet(p16_get(he + 22), he_our_mcs());
    a->he_nss = ((a->he_rx_mcs >> 2) & 3) != 3 && ((a->he_tx_mcs >> 2) & 3) != 3 ? 2 : 1;
    a->he_ops = op && op[1] >= 1 + 4 ? (unsigned)op[3] | (unsigned)op[4] << 8 | (unsigned)op[5] << 16 |
        (unsigned)op[6] << 24 : 0;
    a->ppet_present = 0; memset(a->ppet, 0, sizeof(a->ppet));
    if (phy[6] & 0x80) {                      /* B55: PPE thresholds follow the MCS maps */
        const unsigned char *t = he + 20 + maps;
        unsigned bytes = len - 20 - maps, bit = 7;
        if (bytes >= 1) {
            a->ppet_numss_m1 = t[0] & 7; a->ppet_ru_mask = (t[0] >> 3) & 15; a->ppet_present = 1;
            for (unsigned nss = 0; nss <= a->ppet_numss_m1 && nss < 8; nss++)
                for (unsigned ru = 0; ru < 4; ru++) {
                    if (!(a->ppet_ru_mask & (1u << ru))) continue;
                    uint32_t val = 0;
                    for (unsigned i = 0; i < 6; i++, bit++) {
                        val >>= 1;
                        if (bit / 8 < bytes) val |= (uint32_t)((t[bit / 8] >> (bit % 8)) & 1) << 5;
                    }
                    a->ppet[nss] |= val << (ru * 8);
                }
        }
    }
    a->he = 1;
}
/*
 * (HakiOS) VHT (Wi-Fi 5) and 80 MHz, 5 GHz only. An AP there answers HE only to a station that has VHT as well. Ours: LDPC, short GI
 * at 80 MHz, A-MPDU up to 256 KiB (a window of 64), MCS 0-9 for as many streams as HT. No beamforming, STBC or 160 MHz.
 */
unsigned peach_station_wide_enable = 1;
enum { VHT_OURS = 0x10 | 0x20 | 5u << 23 };
static unsigned vht_our_mcs(void) { return peach_station_nss >= 2 ? 0xfffau : 0xfffeu; }
static unsigned vht_element(unsigned char *out)
{
    memset(out, 0, 14);
    out[0] = 191; out[1] = 12;
    p16(out + 2, VHT_OURS & 0xffff); p16(out + 4, VHT_OURS >> 16);
    p16(out + 6, vht_our_mcs()); p16(out + 10, vht_our_mcs());
    return 14;
}
/* the middle (MHz) of the AP's 80 MHz channel, 0 when it has none that we may use: 36-48, 52-64, 100-112, ... 149-161 */
static unsigned wide_center(const PeachWmi *w, const PeachWmiBss *b)
{
    const unsigned char *ht = find_element(b->ies, b->ie_bytes, 45, 26), *op = find_element(b->ies, b->ie_bytes, 61, 22),
        *vht = find_element(b->ies, b->ie_bytes, 191, 12), *vop = find_element(b->ies, b->ie_bytes, 192, 5);
    unsigned channel, first, center;
    if (!peach_station_wide_enable || !ht || !op || !vht || !vop || b->frequency < 5180 || b->frequency > 5885 ||
        b->frequency % 5) return 0;
    channel = (b->frequency - 5000) / 5;
    first = channel >= 149 ? 149 : 36;
    if ((channel - first) % 4) return 0;
    center = first + (channel - first) / 16 * 16 + 6;
    if (!(ht[2] & 2) || op[2] != channel || !(op[3] & 3) || !(op[3] & 4)) return 0;   /* 40 MHz, and in use */
    if (vop[2] != 1 || vop[3] != center) return 0;  /* 80 MHz (or 160 around it: the second middle says so) */
    if ((p16_get(vht + 6) & 3) == 3) return 0;
    center = 5000 + center * 5;
    return peach_wmi_wide_allowed(w, center) ? center : 0;
}
static void vht_negotiate(PeachWmiAssociation *a, const unsigned char *ap)
{
    a->vht_caps = p16_get(ap + 2) | (uint32_t)p16_get(ap + 4) << 16;
    a->vht_rx_mcs = he_mcs_meet(p16_get(ap + 6), vht_our_mcs());
    a->vht_tx_mcs = he_mcs_meet(p16_get(ap + 10), vht_our_mcs());
    a->vht_nss = ((a->vht_rx_mcs >> 2) & 3) != 3 && ((a->vht_tx_mcs >> 2) & 3) != 3 ? 2 : 1;
    a->vht = (a->vht_rx_mcs & 3) != 3 && (a->vht_tx_mcs & 3) != 3;
}
static void ht_negotiate(PeachWmiAssociation *a, const unsigned char *ap, unsigned wide)
{
    static const unsigned char density[8] = {0, 1, 1, 1, 2, 4, 8, 16};
    unsigned cap = p16_get(ap + 2), ampdu = ap[4];
    a->ht_caps = cap & (0x000c | HT_OURS | (wide ? HT_WIDE : 0));
    a->ht_max_mpdu = (1u << (13 + (ampdu & 3))) - 1;
    a->ht_density = density[(ampdu >> 2) & 7];
    a->ht_rate_caps = 0x08 | ((cap & HT_OURS & 0x20) ? 0x04 : 0);
    a->ht_rate_count = 0; a->ht_nss = 1;
    for (unsigned i = 0; i < 8; i++) if (ap[5] & (1u << i)) a->ht_rates[a->ht_rate_count++] = (unsigned char)i;
    if (peach_station_nss >= 2 && ap[6]) {
        /* (HakiOS) the AP's MCS 8-15 too: two streams, the dual-stream rate flag (WMI_RC_DS_FLAG 1) */
        for (unsigned i = 0; i < 8; i++) if (ap[6] & (1u << i)) a->ht_rates[a->ht_rate_count++] = (unsigned char)(8 + i);
        a->ht_nss = 2; a->ht_rate_caps |= 0x01;
    }
    a->ht = a->ht_rate_count != 0;
}
static int associate(PeachStation *s, const PeachWmiBss *b)
{
    const unsigned char *ap_ht = peach_station_ht_enable && s->wmi->vdev_ht ?
        find_element(b->ies, b->ie_bytes, 45, 26) : NULL;
    header(s, 0); p16(s->frame + 24, s->requested_caps); p16(s->frame + 26, 10);
    unsigned off = 28;
    s->frame[off++] = 0; s->frame[off++] = b->ssid_bytes;
    memcpy(s->frame + off, b->ssid, b->ssid_bytes); off += b->ssid_bytes;
    unsigned first = s->rate_count > 8 ? 8 : s->rate_count;
    s->frame[off++] = 1; s->frame[off++] = first;
    memcpy(s->frame + off, s->rates, first); off += first;
    if (s->rate_count > first) {
        s->frame[off++] = 50; s->frame[off++] = s->rate_count - first;
        memcpy(s->frame + off, s->rates + first, s->rate_count - first); off += s->rate_count - first;
    }
    memcpy(s->frame + off, s->rsn, s->rsn_bytes); off += s->rsn_bytes;
    unsigned qos = wmm_parameters(b->ies, b->ie_bytes);
    if (ap_ht && qos) off += ht_element(s->frame + off, s->wmi->vdev_center);
    if (ap_ht && qos && s->wmi->vdev_center) off += vht_element(s->frame + off);
    if (ap_ht && qos && s->wmi->vdev_he) off += he_element(s->frame + off, s->wmi->vdev_center);
    if (qos) {
        static const unsigned char info[] = {221,7,0,0x50,0xf2,2,0,1,0};
        memcpy(s->frame + off, info, sizeof(info)); off += sizeof(info);
    }
    int err = peach_wmi_mgmt_tx(s->wmi, s->frame, off);
    if (err && err != PeachMhiDeviceError) return err;
    err = response(s, 0x10, 30);
    if (err) return err;
    const unsigned char *p = s->received.frame;
    s->on_air_status = u16(p + 26);
    if (s->on_air_status) return PeachMhiDeviceError;
    PeachWmiAssociation *a = &s->association;
    a->aid = u16(p + 28) & 0x3fff; a->capabilities = u16(p + 24);
    a->protected_network = s->security == PeachStationWpa2Psk;
    a->pmf = s->akm == 8;
    a->qos = qos && wmm_parameters(p + 30, s->received.bytes - 30);
    if (!a->aid || a->aid > 2007 || (a->capabilities & 3) != 1 ||
        !!(a->capabilities & 16) != a->protected_network) return PeachCeProtocol;
    err = rates_from_ies(p + 30, s->received.bytes - 30, b->frequency, a->rates, &a->rate_count);
    if (err) return err;
    /* Every response rate must have been offered, including AP basic rates. */
    for (unsigned i = 0; i < a->rate_count; i++) {
        unsigned found = 0;
        for (unsigned j = 0; j < s->rate_count; j++)
            if ((a->rates[i] & 127) == (s->rates[j] & 127)) found = 1;
        if (!found) return PeachCeProtocol;
    }
    /* HT only when it was offered and the AP's response carries its own HT element too */
    const unsigned char *got_ht = ap_ht && a->qos ? find_element(p + 30, s->received.bytes - 30, 45, 26) : NULL;
    a->ht = 0; a->he = 0; a->vht = 0;
    if (got_ht) ht_negotiate(a, got_ht, s->wmi->vdev_center);
    if (a->ht && s->wmi->vdev_center) {
        const unsigned char *got_vht = find_element(p + 30, s->received.bytes - 30, 191, 12);
        if (got_vht) vht_negotiate(a, got_vht);
    }
    /* (on an 80 MHz channel HE needs VHT beside it) */
    if (a->ht && s->wmi->vdev_he && (a->vht || !s->wmi->vdev_center)) {
        const unsigned char *got_he = find_ext(p + 30, s->received.bytes - 30, 35, 21);
        const unsigned char *op = find_ext(p + 30, s->received.bytes - 30, 36, 4);
        if (!op) op = find_ext(b->ies, b->ie_bytes, 36, 4);
        if (got_he) he_negotiate(a, got_he, op);
    }
    return 0;
}
int peach_station_associate(PeachStation *s, unsigned bss_index, unsigned security)
{
    if (!s || !s->wmi || s->phase != PeachStationIdle || security > PeachStationWpa2Psk ||
        bss_index >= s->wmi->bss_count || !s->wmi->scan_done || s->wmi->scan_active)
        return PeachMhiInvalid;
    const PeachWmiBss *b = &s->wmi->bss[bss_index];
    int err = peach_station_candidate(b, security);
    if (err) return err;
    const PeachWmiRegDomain *reg = &s->wmi->regulatory[s->wmi->radio.phy];
    if (!reg->valid || reg->generation != s->wmi->scan_reg_generation) return PeachMhiInvalid;
    s->security = security; memcpy(s->bssid, b->bssid, 6);
    s->wmi->pmf = 0;                    /* (until the keys are in: PeachRsn.c) */
    if (security) {
        static const unsigned char selected[] = {48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
        memcpy(s->rsn, selected, sizeof(selected)); s->rsn_bytes = sizeof(selected);
        (void)bss_security(security, b, &s->akm);
        if (s->akm == 8) {
            /* SAE; protected management frames able and required; no PMKID; their broadcast ones signed with AES-128-CMAC */
            static const unsigned char more[] = {0xc0,0,0,0,0,15,172,6};
            s->rsn[1] = 26; s->rsn[19] = 8;
            memcpy(s->rsn + 20, more, sizeof(more)); s->rsn_bytes = 28;
        }
    }
    STRY(s, rates_from_ies(b->ies, b->ie_bytes, b->frequency, s->rates, &s->rate_count));
    s->requested_caps = 1u | (b->capability & 0x420) | (security ? 16u : 0);
    s->phase = PeachStationPeer;
    STRY(s, peach_wmi_peer_create(s->wmi, s->bssid, 1));
    STRY(s, wait_peer(s));
    /* (HakiOS) the channel in HT20 mode when the AP offers HT and WMM (and HT is wanted) */
    s->wmi->vdev_ht = peach_station_ht_enable && find_element(b->ies, b->ie_bytes, 45, 26) &&
        wmm_parameters(b->ies, b->ie_bytes);
    {
        /* (HakiOS 2026-12-06) both streams when HT and the AP announces MCS 8-15 in its beacon */
        const unsigned char *ht = find_element(b->ies, b->ie_bytes, 45, 26);
        s->wmi->vdev_streams = s->wmi->vdev_ht && peach_station_nss >= 2 && ht && ht[6] ? 2 : 1;
        /* (HakiOS 2026-12-06) HE20 when HT is on and the AP's beacon has HE capabilities */
        s->wmi->vdev_he = s->wmi->vdev_ht && peach_station_he_enable && find_ext(b->ies, b->ie_bytes, 35, 21);
        s->wmi->vdev_center = s->wmi->vdev_ht ? wide_center(s->wmi, b) : 0;
    }
    STRY(s, peach_wmi_vdev_start(s->wmi, bss_index, 0));
    /* Vendor initializes both default data and non-QoS queues. No BA. */
    STRY(s, peach_wmi_peer_queue(s->wmi, s->htt, s->bssid, 0, peach_rx_queue(s->rx, 0)));
    STRY(s, peach_wmi_peer_queue(s->wmi, s->htt, s->bssid, 16, peach_rx_queue(s->rx, 16)));
    s->phase = PeachStationAuth; STRY(s, s->akm == 8 ? sae_authenticate(s) : authenticate(s));
    s->phase = PeachStationAssoc; STRY(s, associate(s, b));
    STRY(s, peach_wmi_wmm(s->wmi, s->association.qos ? s->received.frame + 30 : NULL,
        s->association.qos ? s->received.bytes - 30 : 0));
    /* WMM APs can use every traffic class, including video and background
     * IP traffic. TID0 was prepared above; queues already exist for 1..7. */
    if (s->association.qos) for (unsigned tid = 1; tid < 8; tid++)
        STRY(s, peach_wmi_peer_queue(s->wmi, s->htt, s->bssid, tid, peach_rx_queue(s->rx, tid)));
    STRY(s, peach_wmi_peer_assoc(s->wmi, s->htt, &s->association));
    STRY(s, peach_wmi_vdev_up(s->wmi));
    STRY(s, peach_tx_bind(s->tx, 0, s->bssid));
    s->tx->qos = s->association.qos;
    s->phase = security ? PeachStationAwaitKeys : PeachStationOpenAssociated;
    return 0; /* caller still has no authorized TX/NIC */
}
/* a management frame that has to be protected once the keys are in: with CCMP's header, the firmware encrypts and signs it */
static int robust_tx(PeachStation *s, unsigned bytes)
{
    if (!s->pmf) return peach_wmi_mgmt_tx(s->wmi, s->frame, bytes);
    if (bytes + 16 > sizeof(s->frame)) return PeachMhiInvalid;
    uint64_t pn = ++s->mgmt_pn;
    memmove(s->frame + 32, s->frame + 24, bytes - 24);
    memset(s->frame + 8 + bytes, 0, 8);
    s->frame[1] |= 0x40;
    s->frame[24] = (unsigned char)pn; s->frame[25] = (unsigned char)(pn >> 8); s->frame[26] = 0; s->frame[27] = 0x20;
    for (unsigned i = 0; i < 4; i++) s->frame[28 + i] = (unsigned char)(pn >> (16 + 8 * i));
    return peach_wmi_mgmt_tx(s->wmi, s->frame, bytes + 16);
}
/* a broadcast frame's signature (element 76, the last 18 bytes: key, packet number, CMAC-128 cut to 8 bytes over addresses and body) */
static int broadcast_genuine(PeachStation *s)
{
    unsigned char *f = s->received.frame, head[20], theirs[8], mac[16];
    unsigned n = s->received.bytes, bad = 0;
    uint64_t pn = 0;
    if (!s->igtk_there || n < 24 + 2 + 18 || f[n - 18] != 76 || f[n - 17] != 16 || u16(f + n - 16) != s->igtk_id) return 0;
    for (unsigned i = 0; i < 6; i++) pn |= (uint64_t)f[n - 14 + i] << (8 * i);
    if (pn <= s->igtk_pn) return 0;
    head[0] = f[0]; head[1] = f[1] & 0xc7;              /* (retry, power save and more data do not count) */
    memcpy(head + 2, f + 4, 18);
    memcpy(theirs, f + n - 8, 8); memset(f + n - 8, 0, 8);
    if (peach_cmac(s->igtk, head, sizeof(head), f + 24, n - 24, mac)) return 0;
    for (unsigned i = 0; i < 8; i++) bad |= mac[i] ^ theirs[i];
    if (bad) return 0;
    s->igtk_pn = pn;
    return 1;
}
/*
 * (wifi_sae) A goodbye that is not signed may be anybody's: the access point is asked whether it still knows us (SA Query). It answers,
 * and the goodbye was forged; or a second passes, and it has forgotten us.
 */
static int goodbye_counts(PeachStation *s)
{
    if (!s->pmf || s->received.guarded) return 1;
    if (s->received.frame[4] & 1) {
        if (broadcast_genuine(s)) return 1;
        s->pmf_forged++; return 0;
    }
    if (!s->sa_asking) {
        s->sa_asking = 1; s->sa_id++; s->sa_reason = s->received.bytes >= 26 ? u16(s->received.frame + 24) : 0xffff;
        s->sa_next = now(s); s->sa_deadline = s->sa_next + 1000000;
    }
    return 0;
}
unsigned peach_station_sa_due(PeachStation *s)
{ return s && s->wmi && s->pmf && !s->error && (s->sa_answer || (s->sa_asking && now(s) >= s->sa_next)); }
int peach_station_sa_query(PeachStation *s)
{
    int err;
    if (!peach_station_sa_due(s)) return 0;
    if (s->sa_answer) {
        s->sa_answer = 0;
        header(s, 0xd0); s->frame[24] = 8; s->frame[25] = 1; p16(s->frame + 26, s->sa_answer_id);
        err = robust_tx(s, 28); s->sa_answered++;
        return err == PeachMhiDeviceError ? 0 : err;
    }
    if (now(s) >= s->sa_deadline) { s->on_air_status = s->sa_reason; return fail(s, PeachMhiDeviceError); }
    s->sa_next = now(s) + 200000;
    header(s, 0xd0); s->frame[24] = 8; p16(s->frame + 26, s->sa_id);
    err = robust_tx(s, 28); s->sa_asked++;
    return err == PeachMhiDeviceError ? 0 : err;
}
int peach_station_poll(PeachStation *s)
{
    if (!s || !s->wmi) return 0;
    if (s->error) return s->error;
    if (s->phase != PeachStationAwaitKeys && s->phase != PeachStationOpenAssociated) return 0;
    const PeachWmiRegDomain *r = &s->wmi->regulatory[s->wmi->radio.phy];
    if (!mapping_live(s) || !r->valid || r->generation != s->wmi->vdev_reg_generation)
        return fail(s, PeachMhiDeviceError);
    for (unsigned budget = 0; budget < PEACH_WMI_MGMT_FRAMES; budget++) {
        int err = peach_wmi_mgmt_rx(s->wmi, &s->received);
        if (err == PeachWmiNoFrame) return 0;
        if (err) return fail(s, err);
        unsigned subtype = s->received.frame[0] & 0xfc;
        if (subtype == 0xc0 || subtype == 0xa0) {
            if (!goodbye_counts(s)) continue;
            s->on_air_status = s->received.bytes >= 26 ? u16(s->received.frame + 24) : 0xffff;
            return fail(s, PeachMhiDeviceError);
        }
        if (subtype == 0xd0 && s->received.guarded && s->received.bytes >= 28 && s->received.frame[24] == 8) {
            const unsigned char *f = s->received.frame;
            if (f[25] == 0) { s->sa_answer = 1; s->sa_answer_id = (uint16_t)u16(f + 26); }
            else if (f[25] == 1 && s->sa_asking && u16(f + 26) == s->sa_id) { s->sa_asking = 0; s->pmf_forged++; }
            continue;
        }
        if (subtype == 0xd0 && s->received.bytes >= 26 && s->received.frame[24] == 3) {
            const unsigned char *f = s->received.frame;
            if (f[25] == 0 && s->received.bytes >= 33) {          /* ADDBA request: answered from the top loop */
                s->ba_requests++;
                if (s->ba_pending) { s->ba_busy++; continue; }
                s->ba_token = f[26]; s->ba_params = u16(f + 27); s->ba_timeout = u16(f + 29);
                s->ba_ssn = u16(f + 31) >> 4; s->ba_pending = 1;
            } else if (f[25] == 2) {                               /* DELBA: the queue keeps its window */
                s->ba_delba++;
            }
        }
    }
    return 0;
}

unsigned peach_station_ba_enable = 1, peach_station_ba_max = 64, peach_station_ba_ssn = 1;
/* (HakiOS 2026-12-06) block-ack taken back for TID: DELBA to the AP (we are the recipient; reason 37 = request
 * declined... 39 = timeout), then the TID on fresh storage with the original non-BA queue (window 1 as first set up).
 * Top loop only, like peach_station_block_ack. */
int peach_station_block_ack_off(PeachStation *s, unsigned tid)
{
    if (!s || !s->wmi || tid > 7 || !s->ba_window[tid]) return 0;
    if (s->phase != PeachStationAwaitKeys && s->phase != PeachStationOpenAssociated) return 0;
    s->ba_window[tid] = 0;
    header(s, 0xd0);
    s->frame[24] = 3; s->frame[25] = 2;
    p16(s->frame + 26, tid << 12);                               /* recipient (initiator bit 11 clear), TID */
    p16(s->frame + 28, 39);
    int err = robust_tx(s, 30);
    if (err && err != PeachMhiDeviceError) return err;
    unsigned slot = peach_station_ba_pool_used;
    if (!peach_station_ba_pool.bytes || (slot + 1) * 512u > peach_station_ba_pool.capacity) return 0;
    PeachMhiDma q = { (unsigned char *)peach_station_ba_pool.bytes + slot * 512u,
                      peach_station_ba_pool.iova + slot * 512u, 512u };
    peach_station_ba_pool_used = slot + 1;
    peach_rx_queue_descriptor(q.bytes, tid, 0, -1);
    int qerr = peach_wmi_peer_queue_ba(s->wmi, s->htt, s->bssid, tid, q, 1);
    s->ba_off++;
    return qerr && s->wmi->error ? s->wmi->error : 0;
}
PeachMhiDma peach_station_ba_pool;
unsigned peach_station_ba_pool_used;
int peach_station_block_ack(PeachStation *s)
{
    if (!s || !s->wmi || !s->ba_pending) return 0;
    if (s->phase != PeachStationAwaitKeys && s->phase != PeachStationOpenAssociated) {
        s->ba_pending = 0; return 0;
    }
    unsigned params = s->ba_params, tid = (params >> 2) & 15, asked = (params >> 6) & 1023;
    unsigned immediate = (params >> 1) & 1, status = 0, window = 0;
    s->ba_pending = 0;
    if (!peach_station_ba_enable || tid > 7 || !immediate || !s->association.qos) {
        status = 37;                                             /* request declined */
    } else {
        /* (HakiOS 2026-12-06) HT allows 64 at most; HE 256 */
        unsigned most = peach_station_ba_max;
        if (!s->association.he && most > 64) most = 64;
        window = asked ? asked : most;
        if (window > most) window = most;
        if (window < 2) status = 37;
    }
    unsigned slot = peach_station_ba_pool_used;
    if (!status && (!peach_station_ba_pool.bytes || (slot + 1) * 512u > peach_station_ba_pool.capacity))
        status = 37;                                             /* no fresh descriptor storage left */
    /* ADDBA response: category 3, action 1, the request's token, status, our parameters (no A-MSDU in A-MPDU,
     * immediate, TID, window), the AP's timeout */
    header(s, 0xd0);
    s->frame[24] = 3; s->frame[25] = 1; s->frame[26] = (unsigned char)s->ba_token;
    p16(s->frame + 27, status);
    p16(s->frame + 29, status ? (params & 0x3c) | 2u : 2u | tid << 2 | window << 6);
    p16(s->frame + 31, s->ba_timeout);
    int err = robust_tx(s, 33);
    s->ba_last_tid = tid; s->ba_last_window = window; s->ba_last_status = status; s->ba_last_error = err;
    if (err && err != PeachMhiDeviceError) { s->ba_failed++; return err; }  /* transport: the caller's to handle */
    if (status) { s->ba_declined++; return 0; }
    /* the TID's queue: fresh 512 B (REO may still cache the old descriptor), the agreed window */
    PeachMhiDma q = { (unsigned char *)peach_station_ba_pool.bytes + slot * 512u,
                      peach_station_ba_pool.iova + slot * 512u, 512u };
    peach_station_ba_pool_used = slot + 1;
    peach_rx_queue_descriptor(q.bytes, tid, window, peach_station_ba_ssn ? (int)s->ba_ssn : -1);
    int qerr = peach_wmi_peer_queue_ba(s->wmi, s->htt, s->bssid, tid, q, window);
    if (qerr) { s->ba_failed++; s->ba_last_error = qerr; return s->wmi->error ? s->wmi->error : 0; }
    s->ba_window[tid] = window; s->ba_answered++;
    return 0;
}
int peach_station_recover_unkeyed(PeachStation *s)
{
    if (!s || !s->wmi || !s->tx || !s->rx || !s->htt) return PeachMhiInvalid;
    PeachWmi *w = s->wmi; PeachTx *t = s->tx;
    if (w->error || s->htt->error || s->rx->error || t->error || w->key_pending)
        return PeachMhiInvalid;
    for (unsigned i = 0; i < 5; i++) if (w->keys[i].installed) return PeachMhiInvalid;
    if (s->phase == PeachStationIdle) return 0; /* selection/PMK failed before setup */
    if (!s->peer_generation) return PeachMhiInvalid;
    (void)peach_tx_authorize(t, 0);
    s->phase = PeachStationFailed; /* no new MLME while teardown polls */
    uint64_t end = now(s) + 10000000;
    while (t->in_flight || w->mgmt_in_flight) {
        int err = progress(s);
        if (err) return err;
        if (now(s) >= end) return PeachMhiTimeout;
        sleep_ms(s);
    }
    int err = peach_wmi_retire_unkeyed(w, s->htt, s->peer_generation);
    if (err) return err;
    PeachMhiDma queues;
    err = w->ops.allocate(w->ops.context, PEACH_RX_QUEUE_BYTES, &queues);
    if (!err) err = peach_rx_new_queues(s->rx, queues);
    if (!err) err = peach_tx_unbind(t);
    if (err) return err;
    return peach_station_init(s, w, s->htt, s->rx, t);
}
