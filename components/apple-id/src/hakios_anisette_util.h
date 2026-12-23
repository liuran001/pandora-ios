/*
 * hakios_anisette_util.h -- Pure-C11 helpers for HakiOS / ios-hyper Apple Auth,
 * Anisette-v3 loopback relay, NAC signer bridge config, APNs identity/token
 * validation, and strict HTTPS domain matching.
 *
 * Adapted from GIT-LINCC/nx789j-hakios-ios26 and UniXNU/UniXNU.
 * Shared by hakios_anisetted.mm, apple_auth_hooks.m, and workbench/apple_auth_test.c.
 */
#ifndef HAKIOS_ANISETTE_UTIL_H
#define HAKIOS_ANISETTE_UTIL_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define HAKIOS_AUTH_STATE_DIR           "/private/var/db/hakios-auth"
#define HAKIOS_AUTH_ADI_DIR             "/private/var/db/hakios-auth/adi"
#define HAKIOS_AUTH_ENABLE_PATH         "/private/var/db/hakios-auth/enable_auth_compat"
#define HAKIOS_AUTH_DISABLE_PATH        "/private/var/db/hakios-auth/disable_auth_compat"
#define HAKIOS_AUTH_ANISETTE_URL_PATH   "/private/var/db/hakios-auth/anisette_url.txt"
#define HAKIOS_AUTH_DEFAULT_ANISETTE    "http://127.0.0.1:6969"
#define HAKIOS_AUTH_NAC_CONF_PATH       "/private/var/db/hakios-auth/nac_signer.conf"
#define HAKIOS_AUTH_APNS_TOKEN_PATH     "/private/var/db/hakios-auth/apns_token.txt"
#define HAKIOS_AUTH_APNS_P12_PRIMARY    "/private/var/db/hakios-auth/apns_identity.p12"
#define HAKIOS_AUTH_APNS_P12_FALLBACK   "/private/var/mobile/Library/ApplePushService/apns_identity.p12"
#define HAKIOS_AUTH_APNS_PASS_PRIMARY   "/private/var/db/hakios-auth/apns_identity.pass"
#define HAKIOS_AUTH_APNS_PASS_FALLBACK  "/private/var/mobile/Library/ApplePushService/apns_identity.pass"

/* Aliases expected by hakios_anisetted.mm */
#define RW_ANISETTE_URL_PATH            HAKIOS_AUTH_ANISETTE_URL_PATH
#define RW_ANISETTE_DEFAULT_RINFO       17106176ULL
#define RW_AUTH_NATIVE_MODE_PATH        "/private/var/db/hakios-auth/auth_native_mode.txt"
#define RW_AUTH_NATIVE_MODE_MAX_BYTES   64
#define RW_AUTH_NATIVE_ITUNES_UA_STR    "iTunes/12.13 (Macintosh; OS X 14.5)"

#define HAKIOS_APNS_P12_MIN_BYTES       256u
#define HAKIOS_APNS_P12_MAX_BYTES       (64u * 1024u)
#define HAKIOS_APNS_PASS_MAX_BYTES      256u
#define HAKIOS_APNS_TOKEN_MIN_HEX       64u
#define HAKIOS_APNS_TOKEN_MAX_HEX       128u
#define HAKIOS_APNS_TOKEN_MAX_BYTES     256LL

#define HAKIOS_NAC_CONF_MAX_BYTES       512LL
#define HAKIOS_NAC_CONF_CACHE_MS        5000LL
#define HAKIOS_NAC_MAX_BODY_BYTES       (1024u * 1024u)
#define HAKIOS_NAC_MAX_REPLY_BYTES      32768u
#define HAKIOS_NAC_NONCE_MIN_LEN        8u
#define HAKIOS_NAC_NONCE_MAX_LEN        128u

#define HAKIOS_POSIX_MODE_IFMT          0170000u
#define HAKIOS_POSIX_MODE_IFREG         0100000u
#define HAKIOS_POSIX_MODE_IWGRP         0000020u
#define HAKIOS_POSIX_MODE_IROTH         0000004u
#define HAKIOS_POSIX_MODE_IWOTH         0000002u

typedef enum {
	RW_AUTH_NATIVE_OFF       = 0,
	RW_AUTH_NATIVE_FAST      = 1,
	RW_AUTH_NATIVE_ITUNES_UA = 2,
} rw_auth_native_mode_t;

static inline bool
rw_anisette_sanitize_url(const char *raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (raw == NULL || out == NULL || cap < 16u) return false;

	const char *s = raw;
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
	if (*s == '\0' || *s == '#') return false;

	size_t len = 0u;
	while (s[len] != '\0' && s[len] != '\r' && s[len] != '\n') len++;
	while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t')) len--;
	if (len == 0u || len >= cap) return false;

	if (len == 3u && (s[0] == 'o' || s[0] == 'O') &&
	    (s[1] == 'f' || s[1] == 'F') && (s[2] == 'f' || s[2] == 'F')) {
		return false;
	}

	bool is_http = (len >= 10u && strncmp(s, "http://", 7u) == 0);
	bool is_https = (len >= 11u && strncmp(s, "https://", 8u) == 0);
	if (!is_http && !is_https) return false;

	size_t host_off = is_https ? 8u : 7u;
	if (host_off >= len || s[host_off] == '/' || s[host_off] == ' ') return false;

	for (size_t i = 0u; i < len; i++) {
		unsigned char ch = (unsigned char)s[i];
		if (ch <= 0x20u || ch >= 0x7fu) return false;
	}

	memcpy(out, s, len);
	out[len] = '\0';
	return true;
}

static inline uint64_t
rw_anisette_parse_rinfo(const char *s)
{
	if (s == NULL || *s == '\0') return RW_ANISETTE_DEFAULT_RINFO;
	while (*s == ' ' || *s == '\t') s++;
	if (*s < '0' || *s > '9') return RW_ANISETTE_DEFAULT_RINFO;
	uint64_t val = 0ULL;
	while (*s >= '0' && *s <= '9') {
		uint64_t d = (uint64_t)(*s - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return RW_ANISETTE_DEFAULT_RINFO;
		val = val * 10ULL + d;
		s++;
	}
	return val > 0ULL ? val : RW_ANISETTE_DEFAULT_RINFO;
}

static inline bool
rw_anisette_parse_http_endpoint(const char *url, char *host_out, size_t host_cap,
    uint16_t *port_out, char *path_out, size_t path_cap)
{
	if (host_out != NULL && host_cap > 0u) host_out[0] = '\0';
	if (path_out != NULL && path_cap > 0u) path_out[0] = '\0';
	if (port_out != NULL) *port_out = 0u;
	if (url == NULL || host_out == NULL || host_cap < 4u || port_out == NULL ||
	    path_out == NULL || path_cap < 2u) {
		return false;
	}
	if (strncmp(url, "http://", 7u) != 0) return false;
	const char *p = url + 7u;
	if (*p == '\0' || *p == '/' || *p == ':' || *p == '[') return false;

	const char *slash = strchr(p, '/');
	const char *auth_end = slash != NULL ? slash : (p + strlen(p));
	const char *colon = NULL;
	for (const char *c = p; c < auth_end; c++) {
		unsigned char ch = (unsigned char)*c;
		if (ch <= 0x20u || ch >= 0x7fu || ch == '@') return false;
		if (*c == ':') {
			if (colon != NULL) return false;
			colon = c;
		}
	}

	const char *host_end = colon != NULL ? colon : auth_end;
	size_t hlen = (size_t)(host_end - p);
	if (hlen == 0u || hlen >= host_cap) return false;

	uint32_t port = 80u;
	if (colon != NULL) {
		const char *pp = colon + 1u;
		if (pp >= auth_end) return false;
		port = 0u;
		for (; pp < auth_end; pp++) {
			if (*pp < '0' || *pp > '9') return false;
			port = port * 10u + (uint32_t)(*pp - '0');
			if (port > 65535u) return false;
		}
		if (port == 0u) return false;
	}

	const char *path = slash != NULL ? slash : "/";
	size_t plen = strlen(path);
	if (plen == 0u || plen >= path_cap) return false;
	for (size_t i = 0u; i < plen; i++) {
		unsigned char ch = (unsigned char)path[i];
		if (ch <= 0x20u || ch >= 0x7fu) return false;
	}

	memcpy(host_out, p, hlen);
	host_out[hlen] = '\0';
	*port_out = (uint16_t)port;
	memcpy(path_out, path, plen + 1u);
	return true;
}

static inline bool
rw_anisette_is_loopback_url(const char *url)
{
	if (url == NULL) return false;
	return (strncmp(url, "http://127.0.0.1:", 17u) == 0 ||
	        strncmp(url, "http://localhost:", 17u) == 0);
}

static inline bool
rw_anisette_find_json_value(const char *body, size_t body_len, const char *key,
    char *val_out, size_t val_cap)
{
	if (val_out != NULL && val_cap > 0u) val_out[0] = '\0';
	if (body == NULL || body_len == 0u || key == NULL || key[0] == '\0') return false;
	size_t klen = strlen(key);
	if (klen + 3u >= body_len) return false;

	for (size_t i = 0u; i + klen + 2u < body_len; i++) {
		if (body[i] != '"') continue;
		if (memcmp(body + i + 1u, key, klen) != 0) continue;
		if (body[i + 1u + klen] != '"') continue;

		size_t pos = i + 2u + klen;
		while (pos < body_len && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\r' || body[pos] == '\n')) pos++;
		if (pos >= body_len || body[pos] != ':') continue;
		pos++;
		while (pos < body_len && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\r' || body[pos] == '\n')) pos++;
		if (pos >= body_len) return false;

		if (body[pos] == '"') {
			pos++;
			size_t start = pos;
			while (pos < body_len && body[pos] != '"') {
				if (body[pos] == '\\' && pos + 1u < body_len) pos += 2u;
				else pos++;
			}
			if (pos >= body_len || pos == start) return false;
			size_t vlen = pos - start;
			if (val_out != NULL && val_cap > 1u) {
				size_t cp = vlen < val_cap - 1u ? vlen : val_cap - 1u;
				memcpy(val_out, body + start, cp);
				val_out[cp] = '\0';
			}
			return true;
		}
		if (body[pos] >= '0' && body[pos] <= '9') {
			size_t start = pos;
			while (pos < body_len && body[pos] >= '0' && body[pos] <= '9') pos++;
			size_t vlen = pos - start;
			if (val_out != NULL && val_cap > 1u) {
				size_t cp = vlen < val_cap - 1u ? vlen : val_cap - 1u;
				memcpy(val_out, body + start, cp);
				val_out[cp] = '\0';
			}
			return true;
		}
		return false;
	}
	return false;
}

static inline bool
rw_anisette_check_json_body(const char *body, size_t body_len,
    bool *has_mid_out, bool *has_otp_out, bool *has_lu_out, uint64_t *rinfo_out)
{
	char tmp[64];
	bool mid = rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD-M", tmp, sizeof(tmp));
	bool otp = rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD", tmp, sizeof(tmp));
	bool lu = rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD-LU", tmp, sizeof(tmp));
	uint64_t rinfo = RW_ANISETTE_DEFAULT_RINFO;
	if (rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD-RINFO", tmp, sizeof(tmp))) {
		rinfo = rw_anisette_parse_rinfo(tmp);
	}
	if (has_mid_out != NULL) *has_mid_out = mid;
	if (has_otp_out != NULL) *has_otp_out = otp;
	if (has_lu_out != NULL) *has_lu_out = lu;
	if (rinfo_out != NULL) *rinfo_out = rinfo;
	return mid && otp;
}

static inline bool
rw_anisette_parse_u64_strict(const char *s, uint64_t *out)
{
	if (out != NULL) *out = 0ULL;
	if (s == NULL || *s < '0' || *s > '9') return false;
	uint64_t val = 0ULL;
	while (*s >= '0' && *s <= '9') {
		uint64_t d = (uint64_t)(*s - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return false;
		val = val * 10ULL + d;
		s++;
	}
	if (*s != '\0' || val == 0ULL) return false;
	if (out != NULL) *out = val;
	return true;
}

/* ---- Strict APNs device token hex & P12 private file stat validation ---- */

static inline bool
hakios_apns_parse_token_hex(const char *raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (raw == NULL || out == NULL || cap <= HAKIOS_APNS_TOKEN_MAX_HEX) return false;

	size_t n = 0u;
	for (size_t i = 0u; raw[i] != '\0'; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c == '\r' || c == '\n') {
			if (c == '\r') {
				if (raw[i + 1u] != '\n' || raw[i + 2u] != '\0') {
					out[0] = '\0';
					return false;
				}
			} else if (raw[i + 1u] != '\0') {
				out[0] = '\0';
				return false;
			}
			break;
		}
		if (n >= HAKIOS_APNS_TOKEN_MAX_HEX) {
			out[0] = '\0';
			return false;
		}
		if (c >= '0' && c <= '9') out[n++] = (char)c;
		else if (c >= 'a' && c <= 'f') out[n++] = (char)c;
		else if (c >= 'A' && c <= 'F') out[n++] = (char)(c + ('a' - 'A'));
		else {
			out[0] = '\0';
			return false;
		}
	}
	if (n < HAKIOS_APNS_TOKEN_MIN_HEX || n > HAKIOS_APNS_TOKEN_MAX_HEX || (n & 1u) != 0u) {
		out[0] = '\0';
		return false;
	}
	out[n] = '\0';
	return true;
}

static inline bool
hakios_private_file_validate_stat(uint32_t st_mode, int64_t st_size, size_t min_len, size_t max_len)
{
	if ((st_mode & HAKIOS_POSIX_MODE_IFMT) != HAKIOS_POSIX_MODE_IFREG) return false;
	/* Reject group-writable, world-readable, or world-writable private-key/passphrase files. */
	if ((st_mode & (HAKIOS_POSIX_MODE_IWGRP | HAKIOS_POSIX_MODE_IROTH | HAKIOS_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size < (int64_t)min_len || (uint64_t)st_size > (uint64_t)max_len) return false;
	return true;
}

/* ---- Optional loopback-only NAC signer config parser (nac_signer.conf) ---- */

typedef struct {
	bool bridge_enabled;
	bool diag_enabled;
	uint16_t port;
	char nonce[HAKIOS_NAC_NONCE_MAX_LEN + 1u];
} hakios_nac_signer_conf_t;

static inline bool
hakios_nac_conf_validate_stat(uint32_t st_mode, uint32_t st_uid, int64_t st_size)
{
	if ((st_mode & HAKIOS_POSIX_MODE_IFMT) != HAKIOS_POSIX_MODE_IFREG) return false;
	if (st_uid != 0u) return false;
	if ((st_mode & (HAKIOS_POSIX_MODE_IWGRP | HAKIOS_POSIX_MODE_IWOTH)) != 0u) return false;
	if (st_size <= 0LL || st_size > HAKIOS_NAC_CONF_MAX_BYTES) return false;
	return true;
}

static inline bool
hakios_nac_parse_loopback_endpoint(const char *val, size_t len, uint16_t *port_out)
{
	static const char k_lo[] = "127.0.0.1:";
	const size_t k_lo_len = sizeof(k_lo) - 1u;
	if (port_out != NULL) *port_out = 0u;
	if (val == NULL || port_out == NULL || len <= k_lo_len || len > k_lo_len + 5u) return false;
	if (memcmp(val, k_lo, k_lo_len) != 0) return false;

	uint32_t port = 0u;
	for (size_t i = k_lo_len; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		if (c < '0' || c > '9') return false;
		port = port * 10u + (uint32_t)(c - '0');
		if (port > 65535u) return false;
	}
	if (port == 0u || port > 65535u) return false;
	*port_out = (uint16_t)port;
	return true;
}

static inline bool
hakios_nac_validate_nonce(const char *val, size_t len, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (val == NULL || out == NULL || cap <= HAKIOS_NAC_NONCE_MAX_LEN) return false;
	if (len < HAKIOS_NAC_NONCE_MIN_LEN || len > HAKIOS_NAC_NONCE_MAX_LEN) return false;
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		bool ok = (c >= '0' && c <= '9') ||
		          (c >= 'a' && c <= 'z') ||
		          (c >= 'A' && c <= 'Z') ||
		          c == '-' || c == '_' || c == '.' || c == ':';
		if (!ok) {
			out[0] = '\0';
			return false;
		}
		out[i] = (char)c;
	}
	out[len] = '\0';
	return true;
}

static inline bool
hakios_nac_parse_bool_tok(const char *val, size_t len, bool *out_val)
{
	if (val == NULL || out_val == NULL || len == 0u || len > 5u) return false;
	if (len == 1u && val[0] == '1') { *out_val = true; return true; }
	if (len == 1u && val[0] == '0') { *out_val = false; return true; }
	char lo[8];
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		lo[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : (char)c;
	}
	lo[len] = '\0';
	if (strcmp(lo, "on") == 0 || strcmp(lo, "true") == 0 || strcmp(lo, "yes") == 0) {
		*out_val = true;
		return true;
	}
	if (strcmp(lo, "off") == 0 || strcmp(lo, "false") == 0 || strcmp(lo, "no") == 0) {
		*out_val = false;
		return true;
	}
	return false;
}

static inline bool
hakios_nac_signer_parse_conf(const char *raw, size_t raw_len, hakios_nac_signer_conf_t *out)
{
	if (out == NULL) return false;
	memset(out, 0, sizeof(*out));
	if (raw == NULL || raw_len == 0u || raw_len > (size_t)HAKIOS_NAC_CONF_MAX_BYTES) return false;

	bool has_endpoint = false;
	bool has_nonce = false;
	bool explicitly_disabled = false;
	bool invalid_bridge_field = false;
	uint16_t parsed_port = 0u;
	char parsed_nonce[HAKIOS_NAC_NONCE_MAX_LEN + 1u];
	parsed_nonce[0] = '\0';

	size_t pos = 0u;
	while (pos < raw_len) {
		size_t line_start = pos;
		while (pos < raw_len && raw[pos] != '\n') {
			if (raw[pos] == '\0') {
				memset(out, 0, sizeof(*out));
				return false;
			}
			pos++;
		}
		size_t line_end = pos;
		if (pos < raw_len && raw[pos] == '\n') pos++;
		if (line_end > line_start && raw[line_end - 1u] == '\r') line_end--;
		while (line_start < line_end && (raw[line_start] == ' ' || raw[line_start] == '\t')) line_start++;
		while (line_end > line_start && (raw[line_end - 1u] == ' ' || raw[line_end - 1u] == '\t')) line_end--;
		if (line_start >= line_end || raw[line_start] == '#') continue;

		const char *line = raw + line_start;
		size_t llen = line_end - line_start;
		const char *eq = (const char *)memchr(line, '=', llen);
		if (eq != NULL) {
			size_t klen = (size_t)(eq - line);
			while (klen > 0u && (line[klen - 1u] == ' ' || line[klen - 1u] == '\t')) klen--;
			const char *val = eq + 1;
			size_t vlen = llen - (size_t)(val - line);
			while (vlen > 0u && (*val == ' ' || *val == '\t')) { val++; vlen--; }
			while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) vlen--;

			if (klen == 8u && memcmp(line, "endpoint", 8u) == 0) {
				if (hakios_nac_parse_loopback_endpoint(val, vlen, &parsed_port)) has_endpoint = true;
				else invalid_bridge_field = true;
			} else if (klen == 5u && memcmp(line, "nonce", 5u) == 0) {
				if (hakios_nac_validate_nonce(val, vlen, parsed_nonce, sizeof(parsed_nonce))) has_nonce = true;
				else invalid_bridge_field = true;
			} else if (klen == 4u && memcmp(line, "diag", 4u) == 0) {
				bool dv = false;
				if (hakios_nac_parse_bool_tok(val, vlen, &dv)) out->diag_enabled = dv;
			} else if (klen == 7u && memcmp(line, "enabled", 7u) == 0) {
				bool ev = false;
				if (hakios_nac_parse_bool_tok(val, vlen, &ev)) {
					if (!ev) explicitly_disabled = true;
				} else {
					invalid_bridge_field = true;
				}
			}
		} else {
			/* Shorthand: "127.0.0.1:<port> <nonce>" */
			size_t sp = 0u;
			while (sp < llen && line[sp] != ' ' && line[sp] != '\t') sp++;
			size_t nstart = sp;
			while (nstart < llen && (line[nstart] == ' ' || line[nstart] == '\t')) nstart++;
			if (sp > 0u && nstart < llen) {
				if (hakios_nac_parse_loopback_endpoint(line, sp, &parsed_port) &&
				    hakios_nac_validate_nonce(line + nstart, llen - nstart, parsed_nonce, sizeof(parsed_nonce))) {
					has_endpoint = true;
					has_nonce = true;
				} else {
					invalid_bridge_field = true;
				}
			}
		}
	}

	if (has_endpoint && has_nonce && !explicitly_disabled && !invalid_bridge_field) {
		out->bridge_enabled = true;
		out->port = parsed_port;
		memcpy(out->nonce, parsed_nonce, sizeof(out->nonce));
	}
	return out->bridge_enabled || out->diag_enabled;
}

/* ---- Strict HTTPS host matching (pure C, host-testable) ---- */

static inline bool
hakios_ascii_streq_ci(const char *a, const char *b)
{
	if (a == NULL || b == NULL) return false;
	while (*a != '\0' && *b != '\0') {
		unsigned char ca = (unsigned char)*a++;
		unsigned char cb = (unsigned char)*b++;
		if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
		if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
		if (ca != cb) return false;
	}
	return *a == '\0' && *b == '\0';
}

static inline bool
hakios_host_matches_domain(const char *host, const char *domain)
{
	if (host == NULL || domain == NULL) return false;
	size_t hlen = strlen(host);
	size_t dlen = strlen(domain);
	if (hlen < dlen || dlen == 0u) return false;
	if (hlen == dlen) return hakios_ascii_streq_ci(host, domain);
	return host[hlen - dlen - 1u] == '.' && hakios_ascii_streq_ci(host + (hlen - dlen), domain);
}

static inline bool
hakios_is_gsa_host(const char *scheme, const char *host)
{
	if (!hakios_ascii_streq_ci(scheme, "https") || host == NULL) return false;
	return hakios_ascii_streq_ci(host, "gsa.apple.com") ||
	       hakios_ascii_streq_ci(host, "gsas.apple.com") ||
	       hakios_ascii_streq_ci(host, "idmsa.apple.com") ||
	       hakios_ascii_streq_ci(host, "idmsa.apple.com.cn");
}

static inline bool
hakios_is_icloud_https_host(const char *scheme, const char *host)
{
	if (!hakios_ascii_streq_ci(scheme, "https") || host == NULL) return false;
	return hakios_host_matches_domain(host, "icloud.com") ||
	       hakios_host_matches_domain(host, "icloud.com.cn");
}

static inline bool
hakios_is_icloud_content_host(const char *host)
{
	return hakios_host_matches_domain(host, "icloud-content.com") ||
	       hakios_host_matches_domain(host, "icloud-content.com.cn");
}

static inline bool
hakios_proc_wants_nac_hooks(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') return false;
	return strcmp(proc, "Preferences") == 0 ||
	       strcmp(proc, "appleaccountd") == 0 ||
	       strcmp(proc, "accountsd") == 0 ||
	       strcmp(proc, "ind") == 0;
}

#endif /* HAKIOS_ANISETTE_UTIL_H */
