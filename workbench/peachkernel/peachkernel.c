/* peachkernel.h */
#include <stdbool.h>
#include <string.h>
#include <sys/random.h>
#include "peachkernel.h"

static uint32_t rol(uint32_t v, unsigned n) { return v << n | v >> (32 - n); }
static uint32_t ror(uint32_t v, unsigned n) { return v >> n | v << (32 - n); }

void
read_random(void *out, uint32_t bytes)
{
	static uint64_t state = 0x20261224;

	for (uint8_t *p = out; bytes != 0; bytes--, p++) {
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		*p = (uint8_t)(state >> 56);
	}
}

static void
sha1_block(uint32_t h[8], const uint8_t *m)
{
	uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

	for (unsigned i = 0; i < 80; i++) {
		w[i] = i < 16 ? (uint32_t)m[i * 4] << 24 | (uint32_t)m[i * 4 + 1] << 16 | (uint32_t)m[i * 4 + 2] << 8 | m[i * 4 + 3] :
		    rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	}
	for (unsigned i = 0; i < 80; i++) {
		uint32_t f = i < 20 ? (b & c) | (~b & d) : i >= 40 && i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
		uint32_t t = rol(a, 5) + f + e + w[i] + (i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6);

		e = d; d = c; c = rol(b, 30); b = a; a = t;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

/* SHA-256's constants: the first 32 bits of the cube roots' fractions of the first 64 primes (of the square roots' for the first 8) */
static uint32_t
root(unsigned prime, bool cube)
{
	uint64_t low = 0, high = (uint64_t)1 << 36;     /* 4.32 fixed point, found by halving */

	while (high - low > 1) {
		uint64_t middle = (low + high) / 2;
		unsigned __int128 power = (unsigned __int128)middle * middle;

		/* (the cube would need 108 bits, its limit 105: both fit) */
		if (cube ? power * middle <= (unsigned __int128)prime << 96 : power <= (unsigned __int128)prime << 64) {
			low = middle;
		} else {
			high = middle;
		}
	}
	return (uint32_t)low;
}

static uint32_t sha256_start[8], sha256_round[64];

static void
sha256_tables(void)
{
	unsigned found = 0;

	for (unsigned n = 2; found < 64; n++) {
		bool prime = true;

		for (unsigned d = 2; d < n; d++) {
			prime = prime && n % d != 0;
		}
		if (prime) {
			if (found < 8) {
				sha256_start[found] = root(n, false);
			}
			sha256_round[found++] = root(n, true);
		}
	}
}

static void
sha256_block(uint32_t h[8], const uint8_t *m)
{
	uint32_t w[64], s[8];

	memcpy(s, h, sizeof(s));
	for (unsigned i = 0; i < 64; i++) {
		w[i] = i < 16 ? (uint32_t)m[i * 4] << 24 | (uint32_t)m[i * 4 + 1] << 16 | (uint32_t)m[i * 4 + 2] << 8 | m[i * 4 + 3] :
		    w[i - 16] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
		    (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10);
	}
	for (unsigned i = 0; i < 64; i++) {
		uint32_t t1 = s[7] + (ror(s[4], 6) ^ ror(s[4], 11) ^ ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + sha256_round[i] + w[i];
		uint32_t t2 = (ror(s[0], 2) ^ ror(s[0], 13) ^ ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));

		memmove(s + 1, s, 28);
		s[4] += t1; s[0] = t1 + t2;
	}
	for (unsigned i = 0; i < 8; i++) {
		h[i] += s[i];
	}
}

static void
update(SHA1_CTX *c, const uint8_t *p, size_t bytes, void (*block)(uint32_t *, const uint8_t *))
{
	for (; bytes != 0; bytes--) {
		c->block[c->bytes++ % 64] = *p++;
		if (c->bytes % 64 == 0) {
			block(c->h, c->block);
		}
	}
}

static void
final(uint8_t *out, unsigned words, SHA1_CTX *c, void (*block)(uint32_t *, const uint8_t *))
{
	uint64_t bits = c->bytes * 8;

	update(c, (const uint8_t *)"\x80", 1, block);
	while (c->bytes % 64 != 56) {
		update(c, (const uint8_t *)"", 1, block);
	}
	for (int i = 7; i >= 0; i--) {
		uint8_t b = (uint8_t)(bits >> (8 * i));

		update(c, &b, 1, block);
	}
	for (unsigned i = 0; i < words * 4; i++) {
		out[i] = (uint8_t)(c->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

void
SHA1Init(SHA1_CTX *c)
{
	*c = (SHA1_CTX){ .h = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 } };
}
void SHA1Update(SHA1_CTX *c, const void *data, size_t bytes) { update(c, data, bytes, sha1_block); }
void SHA1Final(void *out, SHA1_CTX *c) { final(out, 5, c, sha1_block); }
void
SHA256_Init(SHA256_CTX *c)
{
	if (sha256_round[0] == 0) {
		sha256_tables();
	}
	memset(c, 0, sizeof(*c));
	memcpy(c->h, sha256_start, sizeof(c->h));
}
void SHA256_Update(SHA256_CTX *c, const void *data, size_t bytes) { update(c, data, bytes, sha256_block); }
void SHA256_Final(void *out, SHA256_CTX *c) { final(out, 8, c, sha256_block); }

static uint8_t sbox[256], inverse[256];

static uint8_t
times(uint8_t a, uint8_t b)
{
	uint8_t p = 0;

	for (; b != 0; b >>= 1, a = (uint8_t)(a << 1 ^ (a & 0x80 ? 0x1b : 0))) {
		p ^= b & 1 ? a : 0;
	}
	return p;
}

static void
aes_tables(void)
{
	for (unsigned i = 0; i < 256; i++) {
		uint8_t v = 0;

		for (unsigned j = 1; j < 256 && i != 0; j++) {
			if (times((uint8_t)i, (uint8_t)j) == 1) {
				v = (uint8_t)j;
				break;
			}
		}
		v = (uint8_t)(v ^ (v << 1 | v >> 7) ^ (v << 2 | v >> 6) ^ (v << 3 | v >> 5) ^ (v << 4 | v >> 4) ^ 0x63);
		sbox[i] = v;
		inverse[v] = (uint8_t)i;
	}
}

static void
aes(const uint8_t key[16], const uint8_t *in, uint8_t *out, bool decrypt)
{
	static const uint8_t mix[2][4] = { { 2, 3, 1, 1 }, { 14, 11, 13, 9 } };
	uint8_t k[176], s[16], t[16], round = 1;

	if (sbox[0] == 0) {
		aes_tables();
	}
	memcpy(k, key, 16);
	for (unsigned i = 16; i < 176; i++) {
		uint8_t v = k[i - 4];

		if (i % 16 < 4) {
			v = sbox[k[i - i % 4 - 4 + (i + 1) % 4]] ^ (i % 16 == 0 ? round : 0);
		}
		k[i] = k[i - 16] ^ v;
		if (i % 16 == 3) {
			round = times(round, 2);
		}
	}
	for (unsigned i = 0; i < 16; i++) {
		s[i] = in[i] ^ k[(decrypt ? 160 : 0) + i];
	}
	for (unsigned r = 1; r <= 10; r++) {
		for (unsigned i = 0; i < 16; i++) {
			if (decrypt) {
				t[(i + 4 * (i % 4)) % 16] = inverse[s[i]];
			} else {
				t[i] = sbox[s[(i + 4 * (i % 4)) % 16]];
			}
		}
		for (unsigned i = 0; i < 16 && decrypt; i++) {
			t[i] ^= k[(10 - r) * 16 + i];
		}
		for (unsigned i = 0; i < 16; i++) {
			const unsigned column = i & ~3u;

			s[i] = 0;
			for (unsigned j = 0; j < 4; j++) {
				s[i] ^= r == 10 ? (j == 0 ? t[i] : 0) : times(t[column + (i + j) % 4], mix[decrypt][j]);
			}
			s[i] ^= decrypt ? 0 : k[r * 16 + i];
		}
	}
	memcpy(out, s, 16);
}

int aes_encrypt_key128(const unsigned char *key, aes_encrypt_ctx *c) { memcpy(c->key, key, 16); return 0; }
int aes_decrypt_key128(const unsigned char *key, aes_decrypt_ctx *c) { memcpy(c->key, key, 16); return 0; }
int aes_encrypt(const unsigned char *in, unsigned char *out, aes_encrypt_ctx *c) { aes(c->key, in, out, false); return 0; }
int aes_decrypt(const unsigned char *in, unsigned char *out, aes_decrypt_ctx *c) { aes(c->key, in, out, true); return 0; }
