// SPDX-License-Identifier: MIT
// Differential oracle for fairplay_differential.py.
// Prints stable, line-oriented results; decrypted bytes go to a separate file.
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../components/apple-id/src/fpdec.h"

static int
hex_nibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static int
parse_hex16(const char *s, uint8_t out[16])
{
	if (strlen(s) != 32u) return -1;
	for (size_t i = 0u; i < 16u; i++) {
		int hi = hex_nibble(s[i * 2u]);
		int lo = hex_nibble(s[i * 2u + 1u]);
		if (hi < 0 || lo < 0) return -1;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return 0;
}

static void
print_hex16(const uint8_t value[16])
{
	static const char digits[] = "0123456789abcdef";
	for (size_t i = 0u; i < 16u; i++) {
		putchar(digits[value[i] >> 4]);
		putchar(digits[value[i] & 15u]);
	}
	putchar('\n');
}

static uint8_t *
read_file(const char *path, size_t *len_out)
{
	*len_out = 0u;
	FILE *f = fopen(path, "rb");
	if (f == NULL) return NULL;
	if (fseeko(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	off_t end = ftello(f);
	if (end < 0 || (uint64_t)end > (uint64_t)RW_FPDEC_MAX_SUPF_BYTES * 4ULL ||
	    fseeko(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return NULL;
	}
	size_t len = (size_t)end;
	uint8_t *buf = (uint8_t *)malloc(len == 0u ? 1u : len);
	if (buf == NULL) {
		fclose(f);
		return NULL;
	}
	if (len != 0u && fread(buf, 1u, len, f) != len) {
		free(buf);
		fclose(f);
		return NULL;
	}
	if (fclose(f) != 0) {
		free(buf);
		return NULL;
	}
	*len_out = len;
	return buf;
}

static int
write_new_file(const char *path, const uint8_t *buf, size_t len)
{
	FILE *f = fopen(path, "wbx");
	if (f == NULL) return -1;
	bool ok = (len == 0u || fwrite(buf, 1u, len, f) == len);
	if (fclose(f) != 0) ok = false;
	if (!ok) {
		remove(path);
		return -1;
	}
	return 0;
}

static int
key_mode(int argc, char **argv)
{
	if (argc != 5u) {
		fprintf(stderr, "usage: %s key WRAPPED_HEX PAGE_BYTE_OFFSET WORK_HEX\n", argv[0]);
		return 2;
	}
	uint8_t wrapped[16], work[16], page_key[16];
	char *end = NULL;
	errno = 0;
	uint64_t page_offset = strtoull(argv[3], &end, 0);
	if (errno != 0 || end == argv[3] || *end != '\0' ||
	    parse_hex16(argv[2], wrapped) != 0 || parse_hex16(argv[4], work) != 0) {
		fprintf(stderr, "invalid key arguments\n");
		return 2;
	}
	if (rw_fpdec_derive_page_key(wrapped, page_offset, work, page_key) != 0) {
		fprintf(stderr, "page-key derivation failed\n");
		return 1;
	}
	print_hex16(page_key);
	rw_fpdec_secure_zero(work, sizeof(work));
	rw_fpdec_secure_zero(page_key, sizeof(page_key));
	return 0;
}

static int
decrypt_mode(int argc, char **argv)
{
	if (argc != 7u) {
		fprintf(stderr, "usage: %s decrypt MACHO SINF SUPF CREDENTIAL OUTPUT\n", argv[0]);
		return 2;
	}
	size_t macho_len, sinf_len, supf_len, cred_len;
	uint8_t *macho = read_file(argv[2], &macho_len);
	uint8_t *sinf = read_file(argv[3], &sinf_len);
	uint8_t *supf = read_file(argv[4], &supf_len);
	uint8_t *cred_buf = read_file(argv[5], &cred_len);
	if (macho == NULL || sinf == NULL || supf == NULL || cred_buf == NULL) {
		fprintf(stderr, "unable to read input\n");
		goto io_error;
	}

	rw_fpdec_cred_t cred;
	rw_fpdec_err_t err = rw_fpdec_parse_cred(cred_buf, cred_len, &cred);
	if (err != RW_FPDEC_OK) {
		fprintf(stderr, "credential: %s\n", rw_fpdec_err_str(err));
		goto failure;
	}
	rw_fpdec_macho_t before;
	err = rw_fpdec_parse_macho_buf(macho, macho_len, &before);
	if (err != RW_FPDEC_OK) {
		fprintf(stderr, "macho: %s\n", rw_fpdec_err_str(err));
		goto failure;
	}
	for (size_t i = 0u; i < before.slice_count; i++) {
		const rw_fpdec_slice_t *sl = &before.slices[i];
		if (sl->cryptid != 0u) {
			printf("crypt=%zu:%" PRIu32 ":%" PRIu32 ":%" PRIu32 "\n",
			    i, sl->cryptoff, sl->cryptsize, sl->cryptid);
		}
	}
	uint64_t pages = 0u;
	err = rw_fpdec_decrypt_buffer(macho, macho_len, sinf, sinf_len, supf, supf_len,
	    &cred, &pages);
	if (err != RW_FPDEC_OK) {
		fprintf(stderr, "decrypt: %s\n", rw_fpdec_err_str(err));
		goto failure;
	}
	rw_fpdec_macho_t after;
	err = rw_fpdec_parse_macho_buf(macho, macho_len, &after);
	if (err != RW_FPDEC_OK) {
		fprintf(stderr, "clear macho: %s\n", rw_fpdec_err_str(err));
		goto failure;
	}
	for (size_t i = 0u; i < after.slice_count; i++) {
		const rw_fpdec_slice_t *sl = &after.slices[i];
		if (sl->cryptoff != 0u || sl->cryptsize != 0u) {
			printf("clear=%zu:%" PRIu32 "\n", i, sl->cryptid);
		}
	}
	if (write_new_file(argv[6], macho, macho_len) != 0) {
		fprintf(stderr, "unable to write output\n");
		goto io_error;
	}
	printf("pages=%" PRIu64 "\n", pages);
	free(macho);
	free(sinf);
	free(supf);
	free(cred_buf);
	rw_fpdec_secure_zero(&cred, sizeof(cred));
	return 0;

io_error:
	free(macho);
	free(sinf);
	free(supf);
	free(cred_buf);
	return 2;
failure:
	free(macho);
	free(sinf);
	free(supf);
	free(cred_buf);
	rw_fpdec_secure_zero(&cred, sizeof(cred));
	return 1;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s key|decrypt ...\n", argv[0]);
		return 2;
	}
	if (strcmp(argv[1], "key") == 0) return key_mode(argc, argv);
	if (strcmp(argv[1], "decrypt") == 0) return decrypt_mode(argc, argv);
	fprintf(stderr, "unknown mode: %s\n", argv[1]);
	return 2;
}
