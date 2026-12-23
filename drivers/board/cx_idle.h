/*
 * (2026-12-22, boot-arg cx_idle=1, off by default) The vote on the SoC's shared rail CX given back once the modem runs.
 *
 * mpss_body() asks RPMh for cx.lvl 384 (turbo) and mss.lvl 320 before the modem starts, as Linux does. Linux takes both back when the
 * modem says HANDOVER in its SMP2P word ("proxy-unvote": it has asked for what it needs by itself; drivers/remoteproc/qcom_q6v5.c,
 * qcom_q6v5_pas.c's qcom_pas_handover()); here they stayed for the whole run. With this, after HANDOVER:
 *
 *   cx.lvl   one level above what everything that runs in our name can need. It is not only the modem's: the UFS controller,
 *            PCIe, USB and the serial engines (QUPs) hang on CX and Linux votes for each by its clock; here nobody does. So never
 *            under CX_NEEDS, the highest any of them asks for at its fastest, whatever its clock is now:
 *
 *              UFS      403 MHz   nom (256)   kaanapali.dtsi, the ufshc's opp-table
 *              PCIe     gen 3, 4  nom (256)   kaanapali.dtsi, pcie0's opp-table
 *              USB      200 MHz   nom (256)   kaanapali.dtsi, required-opps of the dwc3
 *              QUPs     120, 240 MHz  svs (128)   sm8650.dtsi's qup opp-tables (kaanapali.dtsi has none for them)
 *              display  its levels are of another rail (MMCX); the audio DSP's too (LCX, LMX); the GPU's GMU, the modem, the ADSP and the
 *                       SoCCP vote for themselves, and so do the buses (BCM votes, which RPMh turns into levels by itself)
 *
 *            The level above it in this phone's own list (RPMh's command database) is the margin.
 *   mss.lvl  the modem's own rail, nobody else's: 16 (retention, what the phone's regulator starts with), as Android leaves it.
 *            cx_idle_mss=0: it stays.
 *
 * Too low a level is not refused by anything: the logic on it is too slow for its clock, and what it carries may be wrong (the
 * storage's data among it). Therefore: off by default, never 0, never under CX_NEEDS.
 *
 * Order: only while no start of the modem is under way, and up again before a restart (modem_rails_up() in mpss_power.h; without it
 * the modem is not started). A vote that RPMh does not say done to is followed by the old one, and not tried again.
 *
 * A part of sm8850_dsp.c, whose static functions it uses; workbench/cx_idle_test.c includes it with its own.
 */
#ifndef HAKIOS_CX_IDLE_H
#define HAKIOS_CX_IDLE_H

#define CX_NEEDS        256u                    /* nom: see above */
#define MSS_LEFT        16u                     /* retention */
#define CX_LOOK_MS      500

static LCK_GRP_DECLARE(cx_idle_group, "hakios-cx-idle");
static LCK_MTX_DECLARE(cx_idle_lock, &cx_idle_group);
static uint32_t cx_high, mss_high;              /* what the modem's start voted; 0: nothing yet */
static bool cx_low;                             /* given back now */
static bool cx_starting;                        /* a start of the modem is under way, or failed */
static bool cx_given_up;

/*
 * The level to be asked for: one above the first that is at least CX_NEEDS, in the rail's own list; 0: the list has none under `high`,
 * or it cannot be read. (RPMh's levels are 16 apart at the least: qcom,rpmhpd.h)
 */
static uint32_t
cx_idle_level(uint32_t high)
{
	uint32_t address = 0;
	int needs = rail_position("cx.lvl", CX_NEEDS, &address), top;

	if (needs <= 0 || address == 0 || high <= CX_NEEDS) {
		return 0;
	}
	top = rail_position("cx.lvl", high, &address);
	for (uint32_t level = CX_NEEDS + 16; level < high; level += 16) {
		int at = rail_position("cx.lvl", level, &address);

		if (at > needs && at < top) {
			/* (its exact number, for the log: the last that still gives this one) */
			while (level + 16 < high && rail_position("cx.lvl", level + 16, &address) == at) {
				level += 16;
			}
			return level;
		}
	}
	return 0;
}

/* with the lock held */
static bool
cx_idle_lower(void)
{
	uint32_t level = cx_idle_level(cx_high), mss = mss_high;

	uint32_t give_mss = 1;

	(void)PE_parse_boot_argn("cx_idle_mss", &give_mss, sizeof(give_mss));
	if (give_mss) {
		mss = MIN(MSS_LEFT, mss_high);
	}
	if (level < CX_NEEDS || mss == 0) {
		tell("cx: cx.lvl stays at %u: no level between what is needed (%u) and it in this phone's list\n", cx_high, CX_NEEDS);
		cx_given_up = true;
		return false;
	}
	tell("cx: the modem has handed over: about to ask for cx.lvl %u -> %u, mss.lvl %u -> %u\n", cx_high, level, mss_high, mss);
	if (rails_named2("cx.lvl", level, "mss.lvl", mss)) {
		cx_low = true;
		tell("cx: RPMh has done it: cx.lvl %u -> %u, mss.lvl %u -> %u\n", cx_high, level, mss_high, mss);
		return true;
	}
	cx_given_up = true;
	tell("cx: RPMh DID NOT SAY DONE: the old levels asked for again: %s; not tried again\n",
	    rails_named2("cx.lvl", cx_high, "mss.lvl", mss_high) ? "done" : "NOT DONE EITHER");
	return false;
}

/* one look: the modem's word as it is now. True: nothing more to look for (until a restart) */
static bool
cx_idle_look(uint32_t state)
{
	bool over;

	lck_mtx_lock(&cx_idle_lock);
	/* READY and HANDOVER, not FATAL, and TrustZone's calls for the start are over */
	if (!cx_low && !cx_given_up && !cx_starting && cx_high != 0 && mpss_tz_over && hakios_mpss_state == 1 && (state & 7) == 6) {
		(void)cx_idle_lower();
	}
	over = cx_given_up;
	lck_mtx_unlock(&cx_idle_lock);
	return over;
}

static void
cx_idle_thread(__unused void *arg, __unused wait_result_t w)
{
	uint32_t at = 0, size = 0;

	for (;;) {
		struct smp2p words;

		if (at == 0) {
			at = mpss_item(ITEM_SMP2P_MPSS, &size);
		}
		if (cx_idle_look(at != 0 && smem_peek(at, &words, sizeof(words)) && words.magic == SMP2P_MAGIC ? dsp_state(&words) : 0)) {
			return;
		}
		sleep_ms(cx_low ? 10000 : CX_LOOK_MS);
	}
}

/* (mpss_body(), after its votes) what was voted for the modem's start */
static void
modem_rails_voted(uint32_t cx, uint32_t mss)
{
	thread_t thread;

	if (!option("cx_idle")) {
		return;
	}
	cx_high = cx;
	mss_high = mss;
	tell("cx: cx_idle=1: cx.lvl %u and mss.lvl %u are given back once the modem says HANDOVER\n", cx, mss);
	if (kernel_thread_start(cx_idle_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* (mpss_power.h, before the modem is started again) the votes of its start; false: RPMh did not take them, and it must not be started */
static bool
modem_rails_up(void)
{
	bool up = true;

	lck_mtx_lock(&cx_idle_lock);
	cx_starting = true;
	if (cx_low) {
		up = rails_named2("cx.lvl", cx_high, "mss.lvl", mss_high);
		cx_low = !up;
		tell("cx: before the modem's restart: cx.lvl %u, mss.lvl %u: %s\n", cx_high, mss_high,
		    up ? "voted again" : "NOT VOTED: the modem is not started");
	}
	lck_mtx_unlock(&cx_idle_lock);
	return up;
}

/* (mpss_power.h) it is up again: its next HANDOVER counts */
static void
modem_rails_started(void)
{
	lck_mtx_lock(&cx_idle_lock);
	cx_starting = false;
	lck_mtx_unlock(&cx_idle_lock);
}

#endif /* HAKIOS_CX_IDLE_H */
