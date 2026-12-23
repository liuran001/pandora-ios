/* components/apple-id/src/storepriv.h: the store's session cookies as lines, and the account's name out of the log */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../components/apple-id/src/storepriv.h"

#define CHECK(x)        do { if (!(x)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static bool
usable(const char *text, long long dsid, long long now)
{
	char line[512];
	struct storecookie c;

	snprintf(line, sizeof(line), "%s", text);
	return storecookie_parse(line, &c) && storecookie_usable(&c, dsid, now);
}

static const char *
masked(const char *text, const char *name, long long dsid)
{
	static char out[256];

	snprintf(out, sizeof(out), "%s", text);
	storepriv_mask(out, name, dsid);
	return out;
}

int
main(void)
{
	char line[] = "cookie\tmz_at\ta=b=\titunes.apple.com\t/\tsh\t2000";
	struct storecookie c;

	CHECK(storecookie_parse(line, &c));
	CHECK(strcmp(c.name, "mz_at") == 0 && strcmp(c.value, "a=b=") == 0 && strcmp(c.path, "/") == 0);
	CHECK(c.secure && c.http_only && !c.host_only && c.expires == 2000);
	CHECK(storecookie_usable(&c, 1, 1999));
	CHECK(!storecookie_usable(&c, 1, 2000));                                /* it has ended */

	CHECK(usable("cookie\tn\t\tapple.com\t/\t-\t9", 1, 1));                 /* an empty value is one */
	CHECK(!usable("cookie\t\tv\tapple.com\t/\t-\t9", 1, 1));                /* no name */
	CHECK(!usable("cookie\tn\tv\tapple.com\t/\t-", 1, 1));                  /* a field missing */
	CHECK(!usable("cookie\tn\tv\tapple.com\t/\t-\t9\tx", 1, 1));            /* one too many */
	CHECK(!usable("cookie\tn\tv\tapple.com\t/\t-\t", 1, 1));                /* no time */
	CHECK(!usable("cookie\tn\tv;x\tapple.com\t/\t-\t9", 1, 1));
	CHECK(!usable("cookie\tn\tv\rX: y\tapple.com\t/\t-\t9", 1, 1));
	CHECK(!usable("cookie\tn\tv\tapple.com\tx\t-\t9", 1, 1));               /* a path begins with / */
	CHECK(!usable("done", 1, 1) && !usable("", 1, 1));

	CHECK(storecookie_domain_ok("apple.com") && storecookie_domain_ok("p25-buy.itunes.apple.com"));
	CHECK(!storecookie_domain_ok(".apple.com") && !storecookie_domain_ok("notapple.com"));
	CHECK(!storecookie_domain_ok("apple.com.example.org") && !storecookie_domain_ok("a..apple.com"));
	CHECK(!storecookie_domain_ok("") && !storecookie_domain_ok("com") && !storecookie_domain_ok(NULL));

	/* a cookie named after another account stays behind */
	CHECK(usable("cookie\tmz_at_ssl-1234567\tv\tapple.com\t/\ts\t9", 1234567, 1));
	CHECK(!usable("cookie\tmz_at_ssl-1234567\tv\tapple.com\t/\ts\t9", 7654321, 1));
	CHECK(usable("cookie\tab-12\tv\tapple.com\t/\ts\t9", 7654321, 1));      /* (not an account's number) */
	CHECK(usable("cookie\tab-1234567x\tv\tapple.com\t/\ts\t9", 7654321, 1));

	CHECK(strcmp(masked("<user=a.b+c@mail.example, 12345678>", "a.b+c@mail.example", 12345678),
	    "<user=*****@************, ********>") == 0);
	CHECK(strcmp(masked("user +8612345 x", "+8612345", 0), "user ******** x") == 0);
	CHECK(strcmp(masked("com.apple.account.iTunesStore", "", 0), "com.apple.account.iTunesStore") == 0);
	CHECK(strcmp(masked("@\"NSString\" a@ @b @", NULL, 0), "@\"NSString\" a@ @b @") == 0);
	CHECK(strcmp(masked("143469-2,29", "", 1434), "143469-2,29") == 0);     /* (too short to be a number of Apple's) */
	puts("storepriv: ok");
	return 0;
}
