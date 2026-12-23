/*
 * storepriv.h: two small things about the owner's store account that are plain C, so that the build machine can test
 * them (workbench/storepriv_test.c):
 *
 *   - one session cookie of the store as one line, between installerd (which reads ipatool's jar) and storekitd
 *     (components/apple-id/src/inject_store.c, boot-arg store_session=1);
 *   - a text for the log with the account's name and number taken out.
 *
 * Neither ever prints anything.
 */
#ifndef HAKIOS_STOREPRIV_H
#define HAKIOS_STOREPRIV_H

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the most the whole answer to STORECOOKIES may take: both sides stop there */
#define STORECOOKIES_MAX        (64 * 1024)

struct storecookie {
	char *name;
	char *value;
	char *domain;           /* without a leading dot */
	char *path;
	bool secure;
	bool http_only;
	bool host_only;
	long long expires;      /* seconds since 1970 */
};

/* Apple's own hosts only: "apple.com" or something under it, in lower case, no dot in front */
static inline bool
storecookie_domain_ok(const char *d)
{
	size_t n = d != NULL ? strlen(d) : 0;

	if (n < 9 || n > 200 || d[0] == '.' || strstr(d, "..") != NULL) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		if (!((d[i] >= 'a' && d[i] <= 'z') || (d[i] >= '0' && d[i] <= '9') || d[i] == '-' || d[i] == '.')) {
			return false;
		}
	}
	return strcmp(d + n - 9, "apple.com") == 0 && (n == 9 || d[n - 10] == '.');
}

/* a field may hold nothing that would end it, and nothing a header line must not hold */
static inline bool
storecookie_field_ok(const char *s, bool may_be_empty)
{
	if (s == NULL || (*s == '\0' && !may_be_empty)) {
		return false;
	}
	for (; *s != '\0'; s++) {
		if ((unsigned char)*s < 0x20 || *s == 0x7f || *s == ';') {
			return false;
		}
	}
	return true;
}

/*
 * Apple names some cookies after the account they are for ("...-1234567890"). The jar keeps those of an account signed
 * in before, and one account's cookie must not go out with another's token.
 */
static inline bool
storecookie_name_is_for(const char *name, long long dsid)
{
	const char *dash = strrchr(name, '-');
	size_t digits;

	if (dash == NULL) {
		return true;
	}
	digits = strspn(dash + 1, "0123456789");
	if (digits < 6 || digits > 18 || dash[1 + digits] != '\0') {
		return true;
	}
	return strtoll(dash + 1, NULL, 10) == dsid;
}

static inline bool
storecookie_usable(const struct storecookie *c, long long dsid, long long now)
{
	return storecookie_field_ok(c->name, false) && strchr(c->name, '=') == NULL &&
	    storecookie_field_ok(c->value, true) && storecookie_domain_ok(c->domain) &&
	    storecookie_field_ok(c->path, false) && c->path[0] == '/' && c->expires > now &&
	    storecookie_name_is_for(c->name, dsid);
}

/* "cookie\tNAME\tVALUE\tDOMAIN\tPATH\tFLAGS\tEXPIRES" taken apart in place; false for anything else */
static inline bool
storecookie_parse(char *line, struct storecookie *c)
{
	char *field[7];
	char *end = NULL;
	int n = 0;

	for (char *p = line; p != NULL && n < 7; n++) {
		field[n] = p;
		p = strchr(p, '\t');
		if (p != NULL) {
			if (n == 6) {
				return false;
			}
			*p++ = '\0';
		}
	}
	if (n != 7 || strcmp(field[0], "cookie") != 0) {
		return false;
	}
	c->name = field[1];
	c->value = field[2];
	c->domain = field[3];
	c->path = field[4];
	c->secure = strchr(field[5], 's') != NULL;
	c->http_only = strchr(field[5], 'h') != NULL;
	c->host_only = strchr(field[5], 'o') != NULL;
	c->expires = strtoll(field[6], &end, 10);
	return end != field[6] && *end == '\0';
}

static inline bool
storepriv_word(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
	    c == '%' || c == '+' || c == '-' || (unsigned char)c >= 0x80;
}

static inline void
storepriv_mask_word(char *s, const char *word)
{
	size_t n = word != NULL ? strlen(word) : 0;

	if (n < 5) {
		return;
	}
	for (char *p = s; (p = strstr(p, word)) != NULL; p += n) {
		memset(p, '*', n);
	}
}

/* every mail address, the account's own name (it may be a telephone number) and its number, as stars, in place */
static inline void
storepriv_mask(char *s, const char *name, long long dsid)
{
	char number[24];

	for (char *at = s; (at = strchr(at, '@')) != NULL; at++) {
		char *from = at, *to = at + 1;

		while (from > s && storepriv_word(from[-1])) {
			from--;
		}
		while (storepriv_word(*to)) {
			to++;
		}
		if (from < at && to > at + 1) {
			memset(from, '*', (size_t)(at - from));
			memset(at + 1, '*', (size_t)(to - at - 1));
		}
	}
	storepriv_mask_word(s, name);
	if (dsid > 0) {
		snprintf(number, sizeof(number), "%lld", dsid);
		storepriv_mask_word(s, number);
	}
}

#endif /* HAKIOS_STOREPRIV_H */
