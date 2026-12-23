/*
 * What the multimedia blocks of one Qualcomm SoC ask RPMh for together: the rails mmcx and mxc and the bus clock manager
 * MM1 (memory's port of the camera and of the video decoder). RPMh knows one vote of the application processor's per
 * resource: the last one written wins, so a block that votes for itself alone takes away what another still needs. Each
 * user's wish is kept here, and what is sent is the highest of them. board/soc.c has the one table and its lock, which is
 * held from hakios_mm_vote() until the vote it answered has been sent.
 */
#ifndef HAKIOS_MM_VOTES_H
#define HAKIOS_MM_VOTES_H

#include <stdint.h>

enum hakios_mm_what { HAKIOS_MM_MMCX, HAKIOS_MM_MXC, HAKIOS_MM_MM1_X, HAKIOS_MM_MM1_Y, HAKIOS_MM_WHATS };
enum hakios_mm_user { HAKIOS_MM_CAMERA, HAKIOS_MM_VIDEO, HAKIOS_MM_USERS };

struct hakios_mm_votes {
	uint32_t wish[HAKIOS_MM_WHATS][HAKIOS_MM_USERS];
};

/* `user' wishes for `value' (0: nothing any more); what is to be sent: the highest wish of all */
static inline uint32_t
hakios_mm_vote(struct hakios_mm_votes *votes, enum hakios_mm_what what, enum hakios_mm_user user, uint32_t value)
{
	uint32_t most = 0;

	votes->wish[what][user] = value;
	for (unsigned i = 0; i < HAKIOS_MM_USERS; i++) {
		most = votes->wish[what][i] > most ? votes->wish[what][i] : most;
	}
	return most;
}

#endif /* HAKIOS_MM_VOTES_H */
