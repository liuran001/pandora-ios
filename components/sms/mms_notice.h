/*
 * What a picture message's announcement says (M-Notification.ind, OMA MMS encapsulation 1.2 section 6.2, in a WAP push of
 * WAP-230-WSP): the text message a phone gets when somebody sent it an MMS -- from whom, its subject, how large it is.
 * Plain C on purpose, as it reads what anybody can send: tested by workbench/mms_notice_test.c.
 */
#ifndef HAKIOS_MMS_NOTICE_H
#define HAKIOS_MMS_NOTICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct mms_notice {
	char from[64];                  /* a number or an address, "" if the sender keeps it to themselves */
	char subject[200];              /* as sent (UTF-8 where utf8 says so), "" if there is none */
	bool utf8;
	uint32_t size;                  /* bytes, 0 if not said */
};

/* a WSP variable-length number at *at; false if it does not end within the data or is too large */
static inline bool
mms_uintvar(const uint8_t *p, size_t n, size_t *at, uint32_t *value)
{
	*value = 0;
	for (unsigned i = 0; i < 5 && *at < n; i++) {
		uint8_t b = p[(*at)++];

		if (*value > UINT32_MAX >> 7) {
			return false;
		}
		*value = *value << 7 | (b & 0x7f);
		if (!(b & 0x80)) {
			return true;
		}
	}
	return false;
}

/* a header's value at `at': where its content begins and how long it is; what follows it is at *next (WSP 8.4.1.2) */
static inline bool
mms_value(const uint8_t *p, size_t n, size_t at, size_t *begin, size_t *length, size_t *next)
{
	uint32_t size;

	if (at >= n) {
		return false;
	}
	if (p[at] >= 0x80) {                    /* one byte, itself the value */
		*begin = at;
		*length = 1;
		*next = at + 1;
		return true;
	}
	if (p[at] >= 32) {                      /* text, to its zero */
		const uint8_t *zero = memchr(p + at, 0, n - at);

		if (zero == NULL) {
			return false;
		}
		*begin = at;
		*length = (size_t)(zero - (p + at));
		*next = at + *length + 1;
		return true;
	}
	size = p[at++];
	if (size == 31 && !mms_uintvar(p, n, &at, &size)) {
		return false;
	}
	if (size > n - at) {
		return false;
	}
	*begin = at;
	*length = size;
	*next = at + size;
	return true;
}

/* text of a value: as it is, or behind its character set (an encoded string); cut to what fits */
static inline void
mms_text(const uint8_t *p, size_t length, bool has_set, char *out, size_t room, bool *utf8)
{
	size_t skip = 0;

	*utf8 = !has_set;
	if (has_set && length > 0) {
		if (p[0] >= 0x80) {
			*utf8 = p[0] == 0xea;           /* 106, UTF-8 */
			skip = 1;
		} else if (p[0] < 31) {
			*utf8 = p[0] == 1 && length > 1 && p[1] == 106;
			skip = 1 + (size_t)p[0];
		}
	}
	if (skip < length && (p[skip] == 0x7f || p[skip] == '"')) {
		skip++;                                 /* (the quote before a text that begins with a high byte) */
	}
	length = skip < length ? length - skip : 0;
	if (length > 0 && memchr(p + skip, 0, length) != NULL) {
		length = strlen((const char *)p + skip);
	}
	if (length > room - 1) {
		length = room - 1;
		while (length > 0 && *utf8 && (p[skip + length] & 0xc0) == 0x80) {
			length--;                       /* (no half of a character) */
		}
	}
	if (length > 0) {
		memcpy(out, p + skip, length);
	}
	out[length] = '\0';
}

/* the data of a text message sent to port 2948: true, and what it says, if it announces a picture message */
static inline bool
mms_notice_read(const uint8_t *p, size_t n, struct mms_notice *out)
{
	size_t at = 2, begin, length, next;
	uint32_t headers;
	bool ignored;

	memset(out, 0, sizeof(*out));
	if (n < 4 || p[1] != 0x06 || !mms_uintvar(p, n, &at, &headers) || headers > n - at) {
		return false;                           /* (0x06: a push) */
	}
	at += headers;
	if (n - at < 2 || p[at] != 0x8c || p[at + 1] != 0x82) {
		return false;                           /* (X-Mms-Message-Type: m-notification-ind, always the first) */
	}
	for (at += 2; at < n && p[at] >= 0x80; at = next) {
		uint8_t field = p[at];

		if (!mms_value(p, n, at + 1, &begin, &length, &next)) {
			break;                          /* (cut short: what was read so far is good) */
		}
		if (field == 0x89 && length > 1 && p[begin] == 0x80) {          /* From: an address is there */
			size_t b, l, end;

			if (mms_value(p, begin + length, begin + 1, &b, &l, &end)) {
				mms_text(p + b, l, p[begin + 1] < 32, out->from, sizeof(out->from), &ignored);
				out->from[strcspn(out->from, "/")] = '\0';      /* "+861.../TYPE=PLMN" */
			}
		} else if (field == 0x96) {                                     /* Subject */
			mms_text(p + begin, length, p[at + 1] < 32, out->subject, sizeof(out->subject), &out->utf8);
		} else if (field == 0x8e && length <= 4 && p[at + 1] < 31) {    /* Message-Size */
			for (size_t i = 0; i < length; i++) {
				out->size = out->size << 8 | p[begin + i];
			}
		}
	}
	return true;
}

#endif /* HAKIOS_MMS_NOTICE_H */
