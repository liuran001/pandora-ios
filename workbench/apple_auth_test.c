/*
 * workbench/apple_auth_test.c -- Host unit tests (ASan + UBSan) for
 * components/apple-id/src/hakios_anisette_util.h (Anisette URL/HTTP/JSON helpers,
 * NAC signer config parser & stat validation, APNs token/P12 stat validation,
 * and strict HTTPS host allowlists).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../components/apple-id/src/hakios_anisette_util.h"

static void
test_anisette_url(void)
{
	char out[128];
	assert(rw_anisette_sanitize_url("http://127.0.0.1:6969\n", out, sizeof(out)));
	assert(strcmp(out, "http://127.0.0.1:6969") == 0);
	assert(rw_anisette_is_loopback_url(out));

	assert(rw_anisette_sanitize_url("  http://localhost:6969/reprovision  \r\n", out, sizeof(out)));
	assert(strcmp(out, "http://localhost:6969/reprovision") == 0);
	assert(rw_anisette_is_loopback_url(out));

	assert(!rw_anisette_sanitize_url("off", out, sizeof(out)));
	assert(!rw_anisette_sanitize_url("OFF\n", out, sizeof(out)));
	assert(!rw_anisette_sanitize_url("# comment", out, sizeof(out)));
	assert(!rw_anisette_sanitize_url("ftp://127.0.0.1:6969", out, sizeof(out)));
	assert(!rw_anisette_sanitize_url("http://127.0.0.1:6969/a b", out, sizeof(out)));
	assert(!rw_anisette_is_loopback_url("http://192.168.1.5:6969"));
	assert(!rw_anisette_is_loopback_url("http://127.0.0.1.evil.com:6969"));

	char host[64], path[64];
	uint16_t port = 0;
	assert(rw_anisette_parse_http_endpoint("http://127.0.0.1:6969", host, sizeof(host), &port, path, sizeof(path)));
	assert(strcmp(host, "127.0.0.1") == 0 && port == 6969 && strcmp(path, "/") == 0);
	assert(rw_anisette_parse_http_endpoint("http://127.0.0.1:6969/reprovision", host, sizeof(host), &port, path, sizeof(path)));
	assert(strcmp(path, "/reprovision") == 0);
	assert(!rw_anisette_parse_http_endpoint("https://127.0.0.1:6969", host, sizeof(host), &port, path, sizeof(path)));
	assert(!rw_anisette_parse_http_endpoint("http://127.0.0.1:70000", host, sizeof(host), &port, path, sizeof(path)));
	assert(!rw_anisette_parse_http_endpoint("http://user@127.0.0.1:6969", host, sizeof(host), &port, path, sizeof(path)));
}

static void
test_anisette_json(void)
{
	const char *j = "{\"X-Apple-I-MD-M\":\"AAAA\",\"X-Apple-I-MD\":\"BBBB\",\"X-Apple-I-MD-LU\":\"CCCC\",\"X-Apple-I-MD-RINFO\":\"50660608\"}";
	bool mid = false, otp = false, lu = false;
	uint64_t rinfo = 0;
	assert(rw_anisette_check_json_body(j, strlen(j), &mid, &otp, &lu, &rinfo));
	assert(mid && otp && lu && rinfo == 50660608ULL);

	const char *bad = "{\"X-Apple-I-MD-M\":\"AAAA\"}";
	assert(!rw_anisette_check_json_body(bad, strlen(bad), &mid, &otp, &lu, &rinfo));
	assert(mid && !otp && rinfo == RW_ANISETTE_DEFAULT_RINFO);
}

static void
test_nac_conf(void)
{
	hakios_nac_signer_conf_t conf;
	const char *good = "# Mac NAC relay\nendpoint=127.0.0.1:19836\nnonce=AbCdEf01_23-45.67\ndiag=1\n";
	assert(hakios_nac_signer_parse_conf(good, strlen(good), &conf));
	assert(conf.bridge_enabled && conf.diag_enabled && conf.port == 19836);
	assert(strcmp(conf.nonce, "AbCdEf01_23-45.67") == 0);

	/* Shorthand */
	const char *short_ok = "127.0.0.1:19836 0123456789abcdef\n";
	assert(hakios_nac_signer_parse_conf(short_ok, strlen(short_ok), &conf));
	assert(conf.bridge_enabled && !conf.diag_enabled && conf.port == 19836);

	/* Explicit enabled=0 disables bridge even with valid endpoint+nonce */
	const char *dis = "endpoint=127.0.0.1:19836\nnonce=0123456789abcdef\nenabled=0\n";
	assert(!hakios_nac_signer_parse_conf(dis, strlen(dis), &conf));
	assert(!conf.bridge_enabled);

	/* Reject non-loopback endpoint */
	const char *non_lo = "endpoint=192.168.1.2:19836\nnonce=0123456789abcdef\n";
	assert(!hakios_nac_signer_parse_conf(non_lo, strlen(non_lo), &conf));
	assert(!conf.bridge_enabled);

	/* Reject short or unsafe nonce */
	const char *short_nonce = "endpoint=127.0.0.1:19836\nnonce=short\n";
	assert(!hakios_nac_signer_parse_conf(short_nonce, strlen(short_nonce), &conf));
	assert(!conf.bridge_enabled);

	/* Stat validation: must be regular, uid 0, non-group/world-writable */
	assert(hakios_nac_conf_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0644u, 0u, 64));
	assert(hakios_nac_conf_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0600u, 0u, 64));
	assert(!hakios_nac_conf_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0644u, 501u, 64));
	assert(!hakios_nac_conf_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0664u, 0u, 64));
	assert(!hakios_nac_conf_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0646u, 0u, 64));
	assert(!hakios_nac_conf_validate_stat(0040755u, 0u, 64));
	assert(!hakios_nac_conf_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0600u, 0u, 0));
}

static void
test_apns_token_and_p12_stat(void)
{
	char tok[HAKIOS_APNS_TOKEN_MAX_HEX + 1];
	const char *hex64 = "0123456789ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef\n";
	assert(hakios_apns_parse_token_hex(hex64, tok, sizeof(tok)));
	assert(strlen(tok) == 64);
	assert(strncmp(tok, "0123456789abcdef", 16) == 0);

	/* Reject odd length, too short, whitespace, multi-line, non-hex */
	assert(!hakios_apns_parse_token_hex("0123456789abcdef", tok, sizeof(tok)));
	assert(!hakios_apns_parse_token_hex("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde", tok, sizeof(tok)));
	assert(!hakios_apns_parse_token_hex(" 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", tok, sizeof(tok)));
	assert(!hakios_apns_parse_token_hex("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\nextra", tok, sizeof(tok)));
	assert(!hakios_apns_parse_token_hex("zzzz456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", tok, sizeof(tok)));

	/* P12 file must reject 0644 (world-readable) and group/world-writable */
	assert(hakios_private_file_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0600u, 1693, HAKIOS_APNS_P12_MIN_BYTES, HAKIOS_APNS_P12_MAX_BYTES));
	assert(hakios_private_file_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0400u, 1693, HAKIOS_APNS_P12_MIN_BYTES, HAKIOS_APNS_P12_MAX_BYTES));
	assert(!hakios_private_file_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0644u, 1693, HAKIOS_APNS_P12_MIN_BYTES, HAKIOS_APNS_P12_MAX_BYTES));
	assert(!hakios_private_file_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0620u, 1693, HAKIOS_APNS_P12_MIN_BYTES, HAKIOS_APNS_P12_MAX_BYTES));
	assert(!hakios_private_file_validate_stat(HAKIOS_POSIX_MODE_IFREG | 0600u, 100, HAKIOS_APNS_P12_MIN_BYTES, HAKIOS_APNS_P12_MAX_BYTES));
}

static void
test_domain_matching(void)
{
	assert(hakios_is_gsa_host("https", "gsa.apple.com"));
	assert(hakios_is_gsa_host("HTTPS", "GSAS.APPLE.COM"));
	assert(hakios_is_gsa_host("https", "idmsa.apple.com"));
	assert(hakios_is_gsa_host("https", "idmsa.apple.com.cn"));
	assert(!hakios_is_gsa_host("http", "gsa.apple.com"));
	assert(!hakios_is_gsa_host("https", "evilgsa.apple.com"));
	assert(!hakios_is_gsa_host("https", "gsa.apple.com.evil.com"));

	assert(hakios_is_icloud_https_host("https", "icloud.com"));
	assert(hakios_is_icloud_https_host("https", "setup.icloud.com"));
	assert(hakios_is_icloud_https_host("https", "setup.icloud.com.cn"));
	assert(hakios_is_icloud_https_host("https", "p158-quota.icloud.com"));
	assert(hakios_is_icloud_https_host("https", "gateway.icloud.com"));
	assert(hakios_is_icloud_https_host("https", "gateway.icloud.com.cn"));
	assert(!hakios_is_icloud_https_host("http", "setup.icloud.com"));
	assert(!hakios_is_icloud_https_host("https", "evil-icloud.com"));
	assert(!hakios_is_icloud_https_host("https", "setup.icloud.com.evil.com"));
	assert(!hakios_is_icloud_https_host("https", "buy.itunes.apple.com"));

	assert(hakios_is_icloud_content_host("cvws.icloud-content.com"));
	assert(hakios_is_icloud_content_host("cvws.icloud-content.com.cn"));
	assert(!hakios_is_icloud_content_host("evil-icloud-content.com"));

	assert(hakios_proc_wants_nac_hooks("Preferences"));
	assert(hakios_proc_wants_nac_hooks("accountsd"));
	assert(hakios_proc_wants_nac_hooks("appleaccountd"));
	assert(hakios_proc_wants_nac_hooks("ind"));
	assert(!hakios_proc_wants_nac_hooks("appstored"));
	assert(!hakios_proc_wants_nac_hooks("AppStore"));
	assert(!hakios_proc_wants_nac_hooks("apsd"));
}

int
main(void)
{
	test_anisette_url();
	test_anisette_json();
	test_nac_conf();
	test_apns_token_and_p12_stat();
	test_domain_matching();
	puts("apple_auth_test: ALL PASS");
	return 0;
}
