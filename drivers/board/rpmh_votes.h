/*
 * (2026-12-24, boot-arg vote_census=1, off by default) What this kernel has asked RPMh for and not taken back, by name.
 *
 * With the screen off the SoC's shared rails (cx, mx) and its memory stay up as long as anyone votes for them. Who sleeps is counted by the
 * chip itself (board/idle_probe.c, "who slept"); who of us holds a vote is known to nobody, for a dozen drivers send their own.
 * So each sender notes what it writes (hakios_vote_note()), and board/idle_probe.c says the list half a minute after the screen went
 * off, with the names of the command database. Only noted and said: no vote is changed. Not in the list: the GPU's (its GMU votes by
 * itself), the DSPs' and the modem's own, and what the boot loader left.
 *
 * The idea: mzakamin's UniXNU-iceland (icewake_votelog), yzddmr6's vote cache. The code is our own.
 */
#ifndef HAKIOS_RPMH_VOTES_H
#define HAKIOS_RPMH_VOTES_H

#include <stdbool.h>
#include <stdint.h>

/* a command was written for RPMh (board/idle_probe.c); any thread, the sender's lock held or not */
void hakios_vote_note(uint32_t address, uint32_t data);

#define VOTES_MOST      96u

/* does DATA, last sent to a resource of that kind (board/cmd_db.h's numbers), hold something? */
static inline bool
hakios_vote_holds(unsigned kind, uint32_t address, uint32_t data)
{
	switch (kind) {
	case 5:                                 /* a bus: committed and valid, with a level */
		return (data >> 29 & 1) != 0 && (data & 0x0fffffffu) != 0;
	case 4:                                 /* a regulator: + 0 its voltage, + 4 on or off, + 8 its mode: only "on" holds it */
		return (address & 0xf) == 4 && data != 0;
	default:                                /* a rail's level, a clock: 0 is nothing asked */
		return data != 0;
	}
}

#endif /* HAKIOS_RPMH_VOTES_H */
