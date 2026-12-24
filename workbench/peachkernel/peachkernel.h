/*
 * XNU's SHA-1, SHA-256 and AES-128 as the WCN7880's core (drivers/board/PeachRsn.c, PeachSae.c) calls them, for the host:
 * written after FIPS 180-4 and FIPS 197, to be right and short, not fast. peachkernel.c; peach_sae_test.c checks them first.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint32_t h[8];
	uint8_t block[64];
	uint64_t bytes;
} SHA1_CTX, SHA256_CTX;
typedef struct { uint8_t key[16]; } aes_encrypt_ctx, aes_decrypt_ctx;

void SHA1Init(SHA1_CTX *c);
void SHA1Update(SHA1_CTX *c, const void *data, size_t bytes);
void SHA1Final(void *out, SHA1_CTX *c);
void SHA256_Init(SHA256_CTX *c);
void SHA256_Update(SHA256_CTX *c, const void *data, size_t bytes);
void SHA256_Final(void *out, SHA256_CTX *c);
int aes_encrypt_key128(const unsigned char *key, aes_encrypt_ctx *c);
int aes_decrypt_key128(const unsigned char *key, aes_decrypt_ctx *c);
int aes_encrypt(const unsigned char *in, unsigned char *out, aes_encrypt_ctx *c);
int aes_decrypt(const unsigned char *in, unsigned char *out, aes_decrypt_ctx *c);
