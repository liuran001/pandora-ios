/*
 * Which of two SIMs mobile data goes over: iOS's Settings > Cellular > Cellular Data, and its switch "Allow Cellular Data
 * Switching" (kern.hakios.cellular_data_switching). With the switch on, the other line carries it
 *
 *   during a call on that line       a modem that talks on one SIM does not carry the other one's data meanwhile;
 *   while the chosen line is lost    it is registered with no network, for a while (LOST), and the other one is;
 *
 * and it goes back when the call is over, or the chosen line has been there again for a while (BACK). Every switch ends what is
 * connected, so neither a moment without a network nor a call that nobody takes is one. The choice shown stays the user's.
 *
 * No kernel in it: mpss.c asks every turn, workbench/data_line_test.c every way it can go.
 */
#ifndef HAKIOS_DATA_LINE_H
#define HAKIOS_DATA_LINE_H

#include <stdbool.h>
#include <stdint.h>

#define DATA_LINE_LOST_US       15000000ull     /* the chosen line without a network this long: the other is taken */
#define DATA_LINE_START_US      60000000ull     /* ... when it has not had one since the start (it is still looking) */
#define DATA_LINE_BACK_US       30000000ull     /* back this long: it carries the data again */
#define DATA_LINE_CALL_US       3000000ull      /* a call this long is one */

struct hakios_data_line_in {
	int chosen;                     /* 0 or 1: the user's */
	bool both;                      /* the second SIM is in use */
	bool switching;                 /* the user allows it */
	bool registered[2], calling[2];
};

struct hakios_data_line {
	int chosen;                     /* what the rest is of; -1: nothing yet */
	bool away;                      /* the other line has it, for want of a network */
	bool had;                       /* the chosen line has been registered since */
	uint64_t since;                 /* its registration is what it is since then */
	bool was;
	uint64_t call_since;            /* 0: no call on the other line only */
};

/* the line to be used now, at `now' (microseconds) */
static inline int
hakios_data_line_now(struct hakios_data_line *l, const struct hakios_data_line_in *in, uint64_t now)
{
	int chosen = in->both && in->chosen == 1 ? 1 : 0, other = !chosen;
	bool registered = in->registered[chosen];

	if (!in->both || !in->switching || l->chosen != chosen) {
		l->chosen = in->both && in->switching ? chosen : -1;
		l->away = l->had = false;
		l->was = registered;
		l->since = now;
		l->call_since = 0;
		if (!in->both || !in->switching) {
			return chosen;
		}
	}
	if (registered != l->was) {
		l->was = registered;
		l->since = now;
	}
	l->had = l->had || registered;
	if (!l->away) {
		l->away = !registered && in->registered[other] && now - l->since >= (l->had ? DATA_LINE_LOST_US : DATA_LINE_START_US);
	} else if (registered && (now - l->since >= DATA_LINE_BACK_US || !in->registered[other])) {
		l->away = false;
	}
	if (!in->calling[other] || in->calling[chosen] || !in->registered[other]) {
		l->call_since = 0;
	} else if (l->call_since == 0) {
		l->call_since = now == 0 ? 1 : now;
	}
	if (in->calling[chosen] && registered) {
		return chosen;          /* (a call on the chosen line: not taken away from under it) */
	}
	return l->away || (l->call_since != 0 && now - l->call_since >= DATA_LINE_CALL_US) ? other : chosen;
}

#endif /* HAKIOS_DATA_LINE_H */
