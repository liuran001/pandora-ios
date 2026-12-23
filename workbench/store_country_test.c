/*
 * components/store/store_country.h: the country out of the build's storefront number, and that number out of the switches' file.
 */
#include <assert.h>
#include <stdio.h>
#include "../components/store/store_country.h"

int
main(int argc, char **argv)
{
	char conf[] = "HAKIOS_MAKE_TYPES=1\nHAKIOS_STOREFRONT=143480-1,29\nHAKIOS_TODAY_URL=1\n";
	char last[] = "A=1\nHAKIOS_STOREFRONT=143459", none[] = "A=1\nNOT_HAKIOS_STOREFRONT=143459\n", empty[] = "";

	(void)argv;
	if (argc < 2) {
		puts("all");
		return 0;
	}
	assert(strcmp(hakios_store_country_of("143480-1,29"), "tr") == 0);
	assert(strcmp(hakios_store_country_of("143441"), "us") == 0);
	assert(strcmp(hakios_store_country_of("143465-2,29"), "cn") == 0);
	assert(hakios_store_country_of("1") == NULL && hakios_store_country_of("") == NULL && hakios_store_country_of(NULL) == NULL);
	assert(strcmp(hakios_store_country_line(conf), "143480-1,29") == 0);
	assert(strcmp(hakios_store_country_of(hakios_store_country_line(last)), "ch") == 0);
	assert(hakios_store_country_line(none) == NULL && hakios_store_country_line(empty) == NULL);
	puts("ok all");
	return 0;
}
