/*
 * (2026-12-22) The modem off and on again while the system runs, after it crashed (boot-arg modem_restart=N, mpss_restart.h):
 * the TrustZone and shared-memory half, a part of sm8850_dsp.c, which started it the first time (mpss_body()). As Linux's
 * remoteproc recovery does it (drivers/remoteproc/qcom_q6v5_pas.c: qcom_pas_stop(), then _start(); smem.c's
 * qcom_smem_bust_hwspin_lock_by_host()):
 *
 *   off  TrustZone shuts the image down (PAS 4), then its device tree (0x26); the always-on processor hears "off"; the shared
 *        memory's lock is taken from it if it died holding it; what it last said there (its SMP2P values, its last words,
 *        GLINK's marks) is wiped, so that none of it is taken for the next one's.
 *   on   the always-on processor hears "on"; device tree and image are handed to TrustZone again, written, authenticated and
 *        started, as at boot; its SMP2P is listened to until it says READY.
 *
 * Not done again: the memory regions given to it (dsm partitions, the files' buffer: they stay its own over a restart, in
 * Linux too), the ways to memory (voted once, never taken back), the rails unless cx_idle=1 gave them back (cx_idle.h), the IPA's
 * firmware.
 *
 * The memory at MPSS_MEM and MPSS_DTB_MEM is the modem's from the moment TrustZone has authenticated it until TrustZone has
 * shut it down: a write there meanwhile meets the memory protection, which takes the phone down. So nothing is written unless
 * BOTH shutdowns were answered with success in this very call, and after a start that fails nothing is written any more.
 *
 * It uses the static functions of the file it is included in; workbench/mpss_power_test.c includes it with its own.
 */
#ifndef HAKIOS_MPSS_POWER_H
#define HAKIOS_MPSS_POWER_H

#define LOCK_MODEM              2u              /* the shared memory's lock as the modem holds it: its host number + 1 */
#define PAS_TRIES               50              /* (Linux's decrypt_shutdown: asked again, up to 50 times, while "invalid") */
#define MODEM_START_WAIT_MS     30000u

static volatile bool modem_off;                 /* both shutdowns were answered with success, and nothing was started since */

static bool
modem_image_off(const char *what, uint32_t pas)
{
	uint64_t answer = ~0ull;
	int32_t result = -1;
	unsigned tries = 0;

	do {
		if (tries != 0) {
			sleep_ms(10);
		}
		answer = ~0ull;
		result = scm("to shut the modem down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, pas, 0, 0, &answer);
	} while (++tries < PAS_TRIES && (result == -2 || result == -3));
	tell("hakios: crash restart: %s (PAS %#x): TrustZone %s (%d, %#llx, asked %u times)\n", what, pas,
	    result == 0 && answer == 0 ? "has shut it down" : "DOES NOT SHUT IT DOWN", result, answer, tries);
	return result == 0 && answer == 0;
}

/* The modem has nothing of the memory it was started in: what else was given to it may be taken back. */
bool hakios_modem_is_off(void);

bool
hakios_modem_is_off(void)
{
	return modem_off;
}

/* What the dead modem left in the shared memory; only while it is off. Our own two values go to 0 with it. */
static void
modem_words_wiped(void)
{
	uint32_t size = 0, at = mpss_item(ITEM_SMP2P_MPSS, &size);
	struct smp2p words;

	if (at != 0 && size >= sizeof(words) && smem_peek(at, &words, sizeof(words)) && words.magic == SMP2P_MAGIC) {
		for (uint32_t i = 0; i < words.valid && i < 16; i++) {
			smem_poke(at + SMP2P_AT_VALUE(i), 0);
		}
	}
	/* (ours: "stop" and the answer about the IPA's clock, given anew once it is asked for; names, version and flags stay) */
	at = mpss_item(ITEM_SMP2P_MPSS_OURS, &size);
	if (at != 0 && size >= sizeof(words) && smem_peek(at, &words, sizeof(words)) && words.magic == SMP2P_MAGIC) {
		for (uint32_t i = 0; i < words.valid && i < 16; i++) {
			smem_poke(at + SMP2P_AT_VALUE(i), 0);
		}
	}
	at = mpss_item(ITEM_MPSS_CRASH, &size);
	if (at != 0 && size >= 4) {
		smem_poke(at, 0);
	}
	/* (GLINK's descriptor: both queues empty for whoever looks first) */
	at = mpss_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (at != 0 && size == 32) {
		for (uint32_t mark = 0; mark < 16; mark += 4) {
			smem_poke(at + mark, 0);
		}
	}
	settle();
}

bool hakios_modem_power_off(void);

bool
hakios_modem_power_off(void)
{
	bool image, tree = true;
	uint32_t owner;

	modem_off = false;
	modem_watch_turn++;
	image = modem_image_off("the modem", MPSS_PAS);
	if (!option("mpss_nodtb")) {
		tree = modem_image_off("its device tree", MPSS_DTB_PAS);
	}
	if (!image || !tree) {
		return false;
	}
	printf("mpss: restart: AOP: %s\n", mailbox_send("{class: image, res: load_state, name: modem, val: off}") ? "told" : "NOT TOLD");
	need(&smem_lock);
	owner = rd(smem_lock.base + LOCK_OWNER);
	if (owner == LOCK_MODEM) {
		wr(smem_lock.base + LOCK_OWNER, 0);
		printf("mpss: restart: the modem died holding the shared memory's lock: taken from it (it reads %u)\n",
		    rd(smem_lock.base + LOCK_OWNER));
	}
	modem_words_wiped();
	modem_off = true;
	return true;
}

bool hakios_modem_power_on(void (*listen)(void), const volatile bool *give_up);

/* listen: called while the modem starts (its SMP2P heard and answered); *give_up: the run ends, the wait is cut short */
bool
hakios_modem_power_on(void (*listen)(void), const volatile bool *give_up)
{
	uint64_t began = now_us();
	uint32_t at = 0, size = 0, state = 0, last = ~0u;

	if (!modem_off) {
		printf("mpss: restart: the modem is not known to be off: nothing is written into its memory\n");
		return false;
	}
	if (*give_up || !modem_rails_up()) {
		return false;
	}
	modem_off = false;
	mpss_tz_over = false;           /* (an audio DSP that has not started yet waits for these TrustZone calls too) */
	printf("mpss: restart: AOP: %s\n", mailbox_send("{class: image, res: load_state, name: modem, val: on}") ? "told" : "NOT TOLD");
	if ((!option("mpss_nodtb") && !mpss_one_image(&mpss_dtb_image)) || !mpss_one_image(&mpss_image)) {
		tell("hakios: crash restart: THE MODEM WAS NOT STARTED (%s); see the lines before\n", last_write);
		goto failed;
	}
	modem_watch_start();
	tell("hakios: crash restart: the modem is written and started again, %llu ms\n", (now_us() - began) / 1000);
	began = now_us();
	while (now_us() - began < MODEM_START_WAIT_MS * 1000ull && !*give_up) {
		struct smp2p words;

		listen();
		if (at == 0) {
			at = mpss_item(ITEM_SMP2P_MPSS, &size);
		}
		state = at != 0 && smem_peek(at, &words, sizeof(words)) && words.magic == SMP2P_MAGIC ? dsp_state(&words) : 0;
		if (state != last) {
			printf("mpss: restart: +%llu ms: the modem's state %#x%s%s%s\n", (now_us() - began) / 1000, state,
			    (state & 2) ? " READY" : "", (state & 4) ? " HANDOVER" : "", (state & 1) ? " FATAL" : "");
			last = state;
		}
		if (state & 1) {
			mpss_crash_reason("restart: it failed again");
			break;
		}
		if (state & 2) {
			mpss_tz_over = true;
			modem_rails_started();
			tell("hakios: crash restart: THE MODEM IS UP AGAIN (READY after %llu ms)\n", (now_us() - began) / 1000);
			return true;
		}
		sleep_ms(10);
	}
	tell("hakios: crash restart: no READY from the modem in %llu ms (its state %#x)\n", (now_us() - began) / 1000, state);
failed:
	/* (its memory is not touched any more, whatever TrustZone says to this: mpss_restart.h gives up for good) */
	modem_watch_turn++;
	{
		bool image = modem_image_off("the modem that did not start", MPSS_PAS), tree = true;

		if (!option("mpss_nodtb")) {
			tree = modem_image_off("its device tree", MPSS_DTB_PAS);
		}
		modem_off = image && tree;
	}
	(void)mailbox_send("{class: image, res: load_state, name: modem, val: off}");
	mpss_tz_over = true;
	return false;
}

#endif /* HAKIOS_MPSS_POWER_H */
