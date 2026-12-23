/* A picture message's announcement read (components/sms/mms_notice.h): whole ones, others' data, and broken data. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../components/sms/mms_notice.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define PUSH "\x01\x06\x04\xbe\xaf\x84\x8d"     /* a push, 4 bytes of headers: application/vnd.wap.mms-message ... */
#define MMS "\x8c\x82" "\x98T1234\0" "\x8d\x90"

static bool
read_it(const char *data, size_t size, struct mms_notice *out)
{
	uint8_t *exact = malloc(size ? size : 1);       /* (its own memory: a read past the end is seen by the sanitizer) */
	bool is;

	memcpy(exact, data, size);
	is = mms_notice_read(exact, size, out);
	free(exact);
	return is;
}
#define READ(literal, out) read_it(literal, sizeof(literal) - 1, out)

int
main(void)
{
	struct mms_notice m;

	/* the usual one: a number with its type, a subject in UTF-8, 80,000 bytes */
	CHECK(READ(PUSH MMS "\x89\x1a\x80+8613800138000/TYPE=PLMN\0" "\x96\x08\xea\xe4\xbd\xa0\xe5\xa5\xbd\0" "\x8a\x80"
	    "\x8e\x03\x01\x38\x80" "\x88\x05\x81\x03\x03\xf4\x80" "\x83http://mms.example/1\0", &m));
	CHECK(strcmp(m.from, "+8613800138000") == 0 && strcmp(m.subject, "\xe4\xbd\xa0\xe5\xa5\xbd") == 0 && m.utf8 && m.size == 80000);
	/* a sender who hides, no subject; a subject as plain text; fields not known are stepped over */
	CHECK(READ(PUSH MMS "\x89\x01\x81" "\x8e\x02\x27\x10", &m) && m.from[0] == '\0' && m.subject[0] == '\0' && m.size == 10000);
	CHECK(READ(PUSH MMS "\xb0\x81" "\xb1Some\0" "\xb2\x1f\x03\x01\x02\x03" "\x96Hello\0", &m) && strcmp(m.subject, "Hello") == 0 && m.utf8);
	/* a subject in another character set is handed on as it is, and said so */
	CHECK(READ(PUSH MMS "\x96\x06\x02\x07\xea\xc4\xe3\0", &m) && strcmp(m.subject, "\xc4\xe3") == 0 && !m.utf8);
	/* longer than there is room for: cut, between characters */
	{
		char big[700] = PUSH "\x8c\x82" "\x96";
		size_t at = 7 + 2 + 1;

		for (int i = 0; i < 100; i++, at += 3) {
			memcpy(big + at, "\xe4\xbd\xa0", 3);
		}
		/* (text that begins with a high byte has the quote before it) */
		memmove(big + 11, big + 10, at - 10);
		big[10] = 0x7f;
		CHECK(read_it(big, at + 2, &m) && strlen(m.subject) == 198 && m.utf8);
	}
	/* not one: another push, a message of another type, nothing */
	CHECK(!READ("\x01\x06\x03\xae\xaf\x82" "\x02\x05\x6a", &m));
	CHECK(!READ(PUSH "\x8c\x86" "\x98T\0", &m));
	CHECK(!READ("\x01\x07\x01\xbe\x8c\x82", &m) && !READ("", &m) && !READ("\x01\x06\xff\xff\xff\xff\xff\x7f", &m) && !READ("\x01\x06\x7f\xbe", &m));
	/* broken ones: every beginning of a whole one, and a million changed at random: nothing is read outside */
	{
		static const char whole[] = PUSH MMS "\x89\x1a\x80+8613800138000/TYPE=PLMN\0" "\x96\x08\xea\xe4\xbd\xa0\xe5\xa5\xbd\0" "\x8a\x80"
		    "\x8e\x03\x01\x38\x80" "\x88\x05\x81\x03\x03\xf4\x80" "\x83http://mms.example/1\0";
		char changed[sizeof(whole)];

		for (size_t n = 0; n < sizeof(whole); n++) {
			(void)read_it(whole, n, &m);
		}
		srand(1);
		for (int i = 0; i < 1000000; i++) {
			memcpy(changed, whole, sizeof(whole));
			for (int k = rand() % 6; k >= 0; k--) {
				changed[rand() % sizeof(whole)] = (char)rand();
			}
			(void)read_it(changed, (size_t)rand() % sizeof(whole), &m);
			CHECK(memchr(m.from, 0, sizeof(m.from)) != NULL && memchr(m.subject, 0, sizeof(m.subject)) != NULL);
		}
	}
	printf("mms_notice_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
