/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * WPA3 Personal's exchange: PeachSae.h. Written from IEEE 802.11-2020 (12.4, 12.7.1.7.2, J.10's numbers are the test's), RFC 4493 and
 * "Complete addition formulas for prime order elliptic curves" (Renes, Costello, Batina 2015, algorithm 4). No path and no address
 * here depends on the password or on a secret: what is chosen is chosen by masks.
 */
#include "PeachSae.h"
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
#include <libkern/crypto/aes.h>
#include <sys/random.h>

typedef uint64_t num[4];                /* 256 bits, the lowest word first */
typedef unsigned __int128 wide;
typedef struct { num m, one, square; uint64_t inverse; } modulus;  /* one: 2^256 mod m; square: 2^512 mod m; inverse: -1/m mod 2^64 */
typedef struct { num x, y, z; } point;                             /* projective, Montgomery's form; (0, 1, 0): infinity */

static const num prime = { 0xffffffffffffffffull, 0x00000000ffffffffull, 0, 0xffffffff00000001ull };
static const num order = { 0xf3b9cac2fc632551ull, 0xbce6faada7179e84ull, 0xffffffffffffffffull, 0xffffffff00000000ull };
static const num curve_b = { 0x3bce3c3e27d2604bull, 0x651d06b0cc53b0f6ull, 0xb3ebbd55769886bcull, 0x5ac635d8aa3a93e7ull };

static void erase(void *p, size_t n)
{ volatile unsigned char *v = p; while (n--) *v++ = 0; }
static void load(num r, const unsigned char p[32])
{
    for (unsigned i = 0; i < 4; i++) {
        r[3 - i] = 0;
        for (unsigned j = 0; j < 8; j++) r[3 - i] = r[3 - i] << 8 | p[8 * i + j];
    }
}
static void store(unsigned char p[32], const num a)
{ for (unsigned i = 0; i < 32; i++) p[i] = (unsigned char)(a[3 - i / 8] >> (56 - 8 * (i % 8))); }
static uint64_t add(num r, const num a, const num b)
{
    wide c = 0;
    for (unsigned i = 0; i < 4; i++) { c += (wide)a[i] + b[i]; r[i] = (uint64_t)c; c >>= 64; }
    return (uint64_t)c;
}
static uint64_t sub(num r, const num a, const num b)
{
    uint64_t borrow = 0;
    for (unsigned i = 0; i < 4; i++) {
        wide d = (wide)a[i] - b[i] - borrow;
        r[i] = (uint64_t)d; borrow = (uint64_t)(d >> 64) & 1;
    }
    return borrow;
}
/* r = take is all ones ? a : r */
static void pick(num r, const num a, uint64_t take)
{ for (unsigned i = 0; i < 4; i++) r[i] ^= (r[i] ^ a[i]) & take; }
static uint64_t is_zero(const num a)    /* all ones or none */
{ uint64_t v = a[0] | a[1] | a[2] | a[3]; return ((v | (0 - v)) >> 63) - 1; }
static uint64_t is_same(const num a, const num b)
{ num d; for (unsigned i = 0; i < 4; i++) d[i] = a[i] ^ b[i]; return is_zero(d); }

static void add_mod(num r, const num a, const num b, const modulus *m)
{
    num less;
    uint64_t carry = add(r, a, b), borrow = sub(less, r, m->m);
    pick(r, less, 0 - (carry | (borrow ^ 1)));
}
static void sub_mod(num r, const num a, const num b, const modulus *m)
{
    num more;
    uint64_t borrow = sub(r, a, b);
    (void)add(more, r, m->m);
    pick(r, more, 0 - borrow);
}
/* a b / 2^256 mod m */
static void mul(num r, const num a, const num b, const modulus *m)
{
    uint64_t t[6] = {0};
    num less;
    for (unsigned i = 0; i < 4; i++) {
        wide c = 0;
        for (unsigned j = 0; j < 4; j++) { c += (wide)a[i] * b[j] + t[j]; t[j] = (uint64_t)c; c >>= 64; }
        c += t[4]; t[4] = (uint64_t)c; t[5] = (uint64_t)(c >> 64);
        uint64_t q = t[0] * m->inverse;
        c = ((wide)q * m->m[0] + t[0]) >> 64;
        for (unsigned j = 1; j < 4; j++) { c += (wide)q * m->m[j] + t[j]; t[j - 1] = (uint64_t)c; c >>= 64; }
        c += t[4]; t[3] = (uint64_t)c; t[4] = t[5] + (uint64_t)(c >> 64);
    }
    uint64_t borrow = sub(less, t, m->m);
    memcpy(r, t, sizeof(num));
    pick(r, less, 0 - (t[4] | (borrow ^ 1)));
    erase(t, sizeof(t));
}
static void modulus_make(modulus *m, const num value)
{
    static const num none = {0};
    memcpy(m->m, value, sizeof(num));
    m->inverse = 1;
    for (unsigned i = 0; i < 6; i++) m->inverse *= 2 - value[0] * m->inverse;
    m->inverse = 0 - m->inverse;
    (void)sub(m->one, none, value);     /* (both have their highest bit set) */
    memcpy(m->square, m->one, sizeof(num));
    for (unsigned i = 0; i < 256; i++) add_mod(m->square, m->square, m->square, m);
}
static void into(num r, const num a, const modulus *m) { mul(r, a, m->square, m); }
static void out_of(num r, const num a, const modulus *m) { static const num one = { 1 }; mul(r, a, one, m); }
/* a^e; the exponents are the curve's own numbers, no secret */
static void power(num r, const num a, const num e, const modulus *m)
{
    num v;
    memcpy(v, m->one, sizeof(num));
    for (unsigned i = 256; i--;) {
        mul(v, v, v, m);
        if (e[i / 64] >> (i % 64) & 1) mul(v, v, a, m);
    }
    memcpy(r, v, sizeof(num));
}

/* p + q, whatever they are (the same, opposite, infinity) */
static void point_add(point *r, const point *p, const point *q, const num b, const modulus *m)
{
    num t0, t1, t2, t3, t4, x, y, z;
    mul(t0, p->x, q->x, m); mul(t1, p->y, q->y, m); mul(t2, p->z, q->z, m);
    add_mod(t3, p->x, p->y, m); add_mod(t4, q->x, q->y, m); mul(t3, t3, t4, m);
    add_mod(t4, t0, t1, m); sub_mod(t3, t3, t4, m);
    add_mod(t4, p->y, p->z, m); add_mod(x, q->y, q->z, m); mul(t4, t4, x, m);
    add_mod(x, t1, t2, m); sub_mod(t4, t4, x, m);
    add_mod(x, p->x, p->z, m); add_mod(y, q->x, q->z, m); mul(x, x, y, m);
    add_mod(y, t0, t2, m); sub_mod(y, x, y, m);
    mul(z, b, t2, m); sub_mod(x, y, z, m); add_mod(z, x, x, m); add_mod(x, x, z, m);
    sub_mod(z, t1, x, m); add_mod(x, t1, x, m);
    mul(y, b, y, m); add_mod(t1, t2, t2, m); add_mod(t2, t1, t2, m);
    sub_mod(y, y, t2, m); sub_mod(y, y, t0, m); add_mod(t1, y, y, m); add_mod(y, t1, y, m);
    add_mod(t1, t0, t0, m); add_mod(t0, t1, t0, m); sub_mod(t0, t0, t2, m);
    mul(t1, t4, y, m); mul(t2, t0, y, m); mul(y, x, z, m); add_mod(y, y, t2, m);
    mul(x, t3, x, m); sub_mod(x, x, t1, m);
    mul(z, t4, z, m); mul(t1, t3, t0, m); add_mod(z, z, t1, m);
    memcpy(r->x, x, sizeof(num)); memcpy(r->y, y, sizeof(num)); memcpy(r->z, z, sizeof(num));
}
static void point_multiply(point *r, const num k, const point *p, const num b, const modulus *m)
{
    point v, more;
    memset(&v, 0, sizeof(v)); memcpy(v.y, m->one, sizeof(num));
    for (unsigned i = 256; i--;) {
        point_add(&v, &v, &v, b, m);
        point_add(&more, &v, p, b, m);
        uint64_t take = 0 - (k[i / 64] >> (i % 64) & 1);
        pick(v.x, more.x, take); pick(v.y, more.y, take); pick(v.z, more.z, take);
    }
    *r = v;
    erase(&v, sizeof(v)); erase(&more, sizeof(more));
}
/* x and y as they are sent; -1: infinity */
static int point_affine(unsigned char out[64], const point *p, const modulus *m)
{
    static const num two = { 2 };
    num e, i, v;
    int none = is_zero(p->z) != 0;
    (void)sub(e, m->m, two);
    power(i, p->z, e, m);
    mul(v, p->x, i, m); out_of(v, v, m); store(out, v);
    mul(v, p->y, i, m); out_of(v, v, m); store(out + 32, v);
    erase(i, sizeof(i)); erase(v, sizeof(v));
    return none ? -1 : 0;
}
/* x^3 - 3 x + b */
static void curve_square(num r, const num x, const num b, const modulus *m)
{
    num v, t;
    mul(v, x, x, m); mul(v, v, x, m);
    add_mod(t, x, x, m); add_mod(t, t, x, m);
    sub_mod(v, v, t, m); add_mod(r, v, b, m);
}

/* ---- the hashes ---- */
typedef struct { const void *p; size_t n; } piece;
static void hmac256(const unsigned char *key, size_t key_bytes, const piece *pieces, unsigned count, unsigned char out[32])
{
    unsigned char pad[64] = {0}, inner[32];
    SHA256_CTX c;
    if (key_bytes > sizeof(pad)) {
        SHA256_Init(&c); SHA256_Update(&c, key, key_bytes); SHA256_Final(pad, &c);
    } else memcpy(pad, key, key_bytes);
    for (unsigned i = 0; i < sizeof(pad); i++) pad[i] ^= 0x36;
    SHA256_Init(&c); SHA256_Update(&c, pad, sizeof(pad));
    for (unsigned i = 0; i < count; i++) SHA256_Update(&c, pieces[i].p, pieces[i].n);
    SHA256_Final(inner, &c);
    for (unsigned i = 0; i < sizeof(pad); i++) pad[i] ^= 0x36 ^ 0x5c;
    SHA256_Init(&c); SHA256_Update(&c, pad, sizeof(pad)); SHA256_Update(&c, inner, sizeof(inner)); SHA256_Final(out, &c);
    erase(&c, sizeof(c)); erase(pad, sizeof(pad)); erase(inner, sizeof(inner));
}
void peach_kdf_sha256(const unsigned char *key, size_t key_bytes, const char *label, const void *context, size_t context_bytes,
                      unsigned char *out, size_t out_bytes)
{
    unsigned char counter[2] = {0}, length[2] = { (unsigned char)(out_bytes * 8), (unsigned char)(out_bytes * 8 >> 8) }, block[32];
    const piece pieces[] = { { counter, 2 }, { label, strlen(label) }, { context, context_bytes }, { length, 2 } };
    for (size_t at = 0; at < out_bytes; at += 32) {
        counter[0]++;
        hmac256(key, key_bytes, pieces, 4, block);
        memcpy(out + at, block, out_bytes - at < 32 ? out_bytes - at : 32);
    }
    erase(block, sizeof(block));
}
int peach_cmac(const unsigned char key[16], const void *a, size_t a_bytes, const void *b, size_t b_bytes, unsigned char mac[16])
{
    aes_encrypt_ctx c;
    unsigned char sub_key[16] = {0}, block[16] = {0};
    size_t all = a_bytes + b_bytes, last = all ? (all - 1) / 16 * 16 : 0;
    int bad = aes_encrypt_key128(key, &c) || aes_encrypt(sub_key, sub_key, &c);
    for (unsigned twice = 0; twice < (all != 0 && all % 16 == 0 ? 1u : 2u); twice++) {
        unsigned char carry = (unsigned char)(sub_key[0] >> 7);
        for (unsigned i = 0; i < 16; i++) sub_key[i] = (unsigned char)(sub_key[i] << 1 | (i < 15 ? sub_key[i + 1] >> 7 : 0));
        sub_key[15] ^= (unsigned char)(0x87 & (0 - carry));
    }
    for (size_t at = 0; at < all && !bad; at++) {
        if (at && at % 16 == 0) bad = aes_encrypt(block, block, &c);
        block[at % 16] ^= at < a_bytes ? ((const unsigned char *)a)[at] : ((const unsigned char *)b)[at - a_bytes];
    }
    if (all - last < 16) block[all - last] ^= 0x80;
    for (unsigned i = 0; i < 16; i++) block[i] ^= sub_key[i];
    if (!bad) bad = aes_encrypt(block, mac, &c);
    erase(&c, sizeof(c)); erase(sub_key, sizeof(sub_key)); erase(block, sizeof(block));
    return bad ? -1 : 0;
}

/* ---- the exchange ---- */
/*
 * The password's element: of the numbers made of the two addresses, the password and a counter, the first that is some point's x. At
 * least 40 are always looked at, so that how long it takes says next to nothing about the password.
 */
static int password_element(PeachSae *s, const unsigned char *own, const unsigned char *peer, const void *password, size_t bytes,
                            const num b, const modulus *p)
{
    static const num one = { 1 };
    unsigned char macs[12], seed[32], value[32], prime_bytes[32], counter = 0;
    unsigned first = memcmp(own, peer, 6) > 0;
    uint64_t found = 0, odd = 0;
    num half, quarter, x = {0}, v, y, other;
    memcpy(macs, first ? own : peer, 6); memcpy(macs + 6, first ? peer : own, 6);
    store(prime_bytes, prime);
    (void)sub(half, prime, one);                                        /* (p - 1) / 2, (p + 1) / 4 */
    for (unsigned i = 0; i < 4; i++) half[i] = half[i] >> 1 | (i < 3 ? half[i + 1] << 63 : 0);
    (void)add(quarter, half, one);
    for (unsigned i = 0; i < 4; i++) quarter[i] = quarter[i] >> 1 | (i < 3 ? quarter[i + 1] << 63 : 0);
    while (counter < 200 && (counter < 40 || !found)) {
        counter++;
        const piece pieces[] = { { password, bytes }, { &counter, 1 } };
        hmac256(macs, sizeof(macs), pieces, 2, seed);
        peach_kdf_sha256(seed, 32, "SAE Hunting and Pecking", prime_bytes, 32, value, 32);
        load(v, value);
        uint64_t good = 0 - sub(other, v, prime);                       /* less than p */
        into(v, v, p); curve_square(y, v, b, p); power(y, y, half, p);
        good &= is_same(y, p->one) & ~found;                            /* ... and there is a y */
        pick(x, v, good);
        odd ^= (odd ^ (seed[31] & 1)) & good;
        found |= good;
    }
    curve_square(y, x, b, p); power(y, y, quarter, p);
    out_of(v, y, p);
    static const num none = {0};
    sub_mod(other, none, y, p);
    pick(y, other, 0 - ((v[0] ^ odd) & 1));
    memcpy(s->pwe[0], x, sizeof(num)); memcpy(s->pwe[1], y, sizeof(num));
    erase(seed, sizeof(seed)); erase(value, sizeof(value)); erase(x, sizeof(x)); erase(y, sizeof(y)); erase(v, sizeof(v)); erase(other, sizeof(other));
    return found ? 0 : -1;
}
/* 1 < a < the group's order */
static int scalar_good(const num a)
{
    static const num two = { 2 };
    num t;
    return sub(t, a, order) && !sub(t, a, two);
}
int peach_sae_begin_with(PeachSae *s, const unsigned char own_mac[6], const unsigned char peer_mac[6], const void *password, size_t bytes,
                         const unsigned char random[32], const unsigned char mask_bytes[32])
{
    modulus p, n;
    num b, mask, sum, minus;
    static const num none = {0};
    point e, r;
    peach_sae_clear(s);
    if (!password || !bytes) return -1;
    modulus_make(&p, prime); modulus_make(&n, order); into(b, curve_b, &p);
    load(s->secret, random); load(mask, mask_bytes);
    if (!scalar_good(s->secret) || !scalar_good(mask)) return -1;
    add_mod(sum, s->secret, mask, &n);
    if (!scalar_good(sum) || password_element(s, own_mac, peer_mac, password, bytes, b, &p)) return -1;
    memcpy(e.x, s->pwe[0], sizeof(num)); memcpy(e.y, s->pwe[1], sizeof(num)); memcpy(e.z, p.one, sizeof(num));
    point_multiply(&r, mask, &e, b, &p);
    sub_mod(minus, none, r.y, &p); memcpy(r.y, minus, sizeof(num));
    store(s->own, sum);
    int bad = point_affine(s->own + 32, &r, &p);
    erase(mask, sizeof(mask)); erase(&e, sizeof(e)); erase(&r, sizeof(r));
    s->ready = !bad;
    return bad;
}
int peach_sae_begin(PeachSae *s, const unsigned char own_mac[6], const unsigned char peer_mac[6], const void *password, size_t bytes)
{
    unsigned char random[32], mask[32];
    int bad = -1;
    /* (a number that is out of range comes once in 2^32: another one then) */
    for (unsigned i = 0; i < 4 && bad; i++) {
        read_random(random, 32); read_random(mask, 32);
        bad = peach_sae_begin_with(s, own_mac, peer_mac, password, bytes, random, mask);
    }
    erase(random, sizeof(random)); erase(mask, sizeof(mask));
    return bad;
}
int peach_sae_commit(PeachSae *s, const unsigned char peer[PEACH_SAE_COMMIT])
{
    static const unsigned char zero[32];
    modulus p, n;
    num b, scalar, own, t;
    point e, r;
    unsigned char shared[64], seed[32], keys[64], sum[32];
    if (!s->ready) return -1;
    if (!memcmp(peer, s->own, 32) || !memcmp(peer + 32, s->own + 32, 64)) return -1;   /* our own message sent back */
    modulus_make(&p, prime); modulus_make(&n, order); into(b, curve_b, &p);
    load(scalar, peer); load(e.x, peer + 32); load(e.y, peer + 64);
    if (!scalar_good(scalar) || !sub(t, e.x, prime) || !sub(t, e.y, prime)) return -1;
    into(e.x, e.x, &p); into(e.y, e.y, &p); memcpy(e.z, p.one, sizeof(num));
    curve_square(t, e.x, b, &p); mul(r.x, e.y, e.y, &p);
    if (!is_same(t, r.x)) return -1;                                    /* not on the curve */
    memcpy(s->peer, peer, PEACH_SAE_COMMIT);
    /* K = rand (their scalar PWE + their element) */
    memcpy(r.x, s->pwe[0], sizeof(num)); memcpy(r.y, s->pwe[1], sizeof(num)); memcpy(r.z, p.one, sizeof(num));
    point_multiply(&r, scalar, &r, b, &p);
    point_add(&r, &r, &e, b, &p);
    point_multiply(&r, s->secret, &r, b, &p);
    int bad = point_affine(shared, &r, &p);
    if (!bad) {
        const piece k = { shared, 32 };
        hmac256(zero, 32, &k, 1, seed);
        load(own, s->own); add_mod(own, own, scalar, &n); store(sum, own);
        peach_kdf_sha256(seed, 32, "SAE KCK and PMK", sum, 32, keys, 64);
        memcpy(s->kck, keys, 32); memcpy(s->pmk, keys + 32, 32);
        s->ready = 2;
    }
    erase(&r, sizeof(r)); erase(shared, sizeof(shared)); erase(seed, sizeof(seed)); erase(keys, sizeof(keys));
    return bad;
}
static void confirm(const PeachSae *s, unsigned count, const unsigned char *first, const unsigned char *second, unsigned char out[32])
{
    const unsigned char number[2] = { (unsigned char)count, (unsigned char)(count >> 8) };
    const piece pieces[] = { { number, 2 }, { first, PEACH_SAE_COMMIT }, { second, PEACH_SAE_COMMIT } };
    hmac256(s->kck, 32, pieces, 3, out);
}
void peach_sae_sign(const PeachSae *s, unsigned count, unsigned char out[PEACH_SAE_CONFIRM])
{ confirm(s, count, s->own, s->peer, out); }
int peach_sae_verify(const PeachSae *s, unsigned count, const unsigned char theirs[PEACH_SAE_CONFIRM])
{
    unsigned char expected[32], v = 0;
    if (s->ready != 2) return -1;
    confirm(s, count, s->peer, s->own, expected);
    for (unsigned i = 0; i < 32; i++) v |= expected[i] ^ theirs[i];
    erase(expected, sizeof(expected));
    return v ? -1 : 0;
}
void peach_sae_clear(PeachSae *s) { erase(s, sizeof(*s)); }
