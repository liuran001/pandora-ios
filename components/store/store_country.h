/*
 * store_country.h -- the country ("tr") of the store this phone was built for: HAKIOS_STOREFRONT in
 * /var/hakios-store.conf ("143480-1,29"; the build's STORE_COUNTRY). It was "ch" by hand here, whoever's phone it was: an
 * app that is not in the Swiss store was not found, and its size and price were the Swiss ones.
 * hakios_store_country_of() is plain C: workbench/store_country_test.c.
 */
#ifndef HAKIOS_STORE_COUNTRY_H
#define HAKIOS_STORE_COUNTRY_H
#include <stdlib.h>
#include <string.h>

/* Apple's storefront numbers; NULL for one that is not in the list */
static inline const char *
hakios_store_country_of(const char *storefront)
{
	static const struct { int number; char code[3]; } all[] = {
		{ 143441, "us" }, { 143442, "fr" }, { 143443, "de" }, { 143444, "gb" }, { 143445, "at" }, { 143446, "be" },
		{ 143447, "fi" }, { 143448, "gr" }, { 143449, "ie" }, { 143450, "it" }, { 143451, "lu" }, { 143452, "nl" },
		{ 143453, "pt" }, { 143454, "es" }, { 143455, "ca" }, { 143456, "se" }, { 143457, "no" }, { 143458, "dk" },
		{ 143459, "ch" }, { 143460, "au" }, { 143461, "nz" }, { 143462, "jp" }, { 143463, "hk" }, { 143464, "sg" },
		{ 143465, "cn" }, { 143466, "kr" }, { 143467, "in" }, { 143468, "mx" }, { 143469, "ru" }, { 143470, "tw" },
		{ 143471, "vn" }, { 143472, "za" }, { 143473, "my" }, { 143474, "ph" }, { 143475, "th" }, { 143476, "id" },
		{ 143477, "pk" }, { 143478, "pl" }, { 143479, "sa" }, { 143480, "tr" }, { 143481, "ae" }, { 143482, "hu" },
		{ 143483, "cl" }, { 143485, "pa" }, { 143486, "lk" }, { 143487, "ro" }, { 143489, "cz" }, { 143491, "il" },
		{ 143492, "ua" }, { 143493, "kw" }, { 143494, "hr" }, { 143495, "cr" }, { 143496, "sk" }, { 143497, "lb" },
		{ 143498, "qa" }, { 143499, "si" }, { 143501, "co" }, { 143502, "ve" }, { 143503, "br" }, { 143504, "gt" },
		{ 143505, "ar" }, { 143506, "sv" }, { 143507, "pe" }, { 143508, "do" }, { 143509, "ec" }, { 143510, "hn" },
		{ 143511, "jm" }, { 143512, "ni" }, { 143513, "py" }, { 143514, "uy" }, { 143515, "mo" }, { 143516, "eg" },
		{ 143517, "kz" }, { 143518, "ee" }, { 143519, "lv" }, { 143520, "lt" }, { 143521, "mt" }, { 143526, "bg" },
	};
	int n = storefront != NULL ? atoi(storefront) : 0;

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (all[i].number == n) {
			return all[i].code;
		}
	}
	return NULL;
}

/* the storefront out of the switches' file (KEY=VALUE lines); NULL: not there. The text is cut at the value's end. */
static inline const char *
hakios_store_country_line(char *conf)
{
	static const char key[] = "HAKIOS_STOREFRONT=";

	for (char *at = conf; at != NULL && *at != '\0';) {
		char *end = strchr(at, '\n');

		if (strncmp(at, key, sizeof(key) - 1) == 0) {
			if (end != NULL) {
				*end = '\0';
			}
			return at + sizeof(key) - 1;
		}
		at = end != NULL ? end + 1 : NULL;
	}
	return NULL;
}

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <unistd.h>

static inline NSString *
hakios_store_country(void)
{
	static NSString *country;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char text[4096];
		int fd = open("/var/hakios-store.conf", O_RDONLY | O_CLOEXEC);
		ssize_t n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : 0;
		const char *code;

		if (fd >= 0) {
			close(fd);
		}
		text[n > 0 ? n : 0] = '\0';
		code = hakios_store_country_of(hakios_store_country_line(text));
		country = @(code != NULL ? code : "us");
	});
	return country;
}
#endif
#endif
