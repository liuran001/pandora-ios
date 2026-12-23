/*
 * (2026-12-22) The modem started again after it crashed, without a reboot; a part of mpss.c. Off unless asked for:
 *
 *   modem_restart=N        at most N restarts in a run (at most 3). Without it a crashed modem stays dead until the next boot.
 *   modem_again=1          (mpss.c's, step 4) also needed for a modem that really crashed: it cannot say that it has stopped,
 *                          and a DSP started after an unacknowledged stop has reset this family of phones before (the Wi-Fi's,
 *                          twice). Without it only modem_restart_test's restart, whose stop is acknowledged, is done.
 *   modem_restart_test=S   once, S seconds after the modem is up: it is asked to stop as at a run's end (SMP2P "stop", its
 *                          acknowledgement waited for) and then treated as if it had crashed. That is all of the restart but
 *                          the crash: there is no known harmless way to make the modem's firmware or the IPA really fail.
 *
 * Linux's order (remoteproc's recovery; qcom_common.c's subdevices; ipa_modem.c; net/qrtr), and Android's for the IPA:
 *   1  iOS sees no service; our questions stop, the link's thread ends; every client hears that its service is gone (QRTR's
 *      "bye") and is closed; what was going on is told as over: calls ended, texts under way counted as failed, no data
 *   2  the IPA is cleaned up after the modem (ipa.c, hakios_ipa_modem_crashed()), while its memory is still its own
 *   3  TrustZone shuts it down; then image and device tree are written, authenticated and started again (mpss_power.h)
 *   4  steps 8 to 11 as at boot: GLINK, QRTR, its files (as it left them: they are in memory of ours), the IPA's
 *      INIT_DRIVER (with "restarted": the IPA's microcontroller runs already), DMS, NAS, WDS, WMS, VOICE and IMS, LOC
 * Whatever does not go as it should ends it there: nothing is written into memory TrustZone has not taken from the modem, the
 * modem stays off, iOS goes on showing no service, and "hakios: crash restart: GIVEN UP" says why.
 */
#ifndef HAKIOS_MPSS_RESTART_H
#define HAKIOS_MPSS_RESTART_H

extern bool hakios_modem_power_off(void);                                               /* mpss_power.h, in sm8850_dsp.c */
extern bool hakios_modem_power_on(void (*listen)(void), const volatile bool *give_up);

extern bool hakios_modem_is_off(void);

/* (steps 8 to 11 are run again; a pointer for workbench/mpss_driver_test.c's sake) */
static bool (*const *modem_restart_steps)(void) = steps;

static LCK_MTX_DECLARE(restart_lock, &mpss_lock_group);

/* Whether a crash (one the modem did not announce by stopping when asked) would be followed by a restart. */
static bool
modem_restart_comes(void)
{
	return modem_restarts < modem_restart_limit && modem_restart_unasked && !restart_off;
}

/* (sm8850_dsp.c) a watchdog's bark is the link's thread's to hear */
bool
hakios_modem_crash_handled(void)
{
	return modem_restart_comes() && link_runs;
}

/* ---- 1: nothing of the dead modem kept ------------------------------------------------------------------ */

static void
probe_forgotten(struct probe_client *c)
{
	if (c->port != NULL) {
		qrtr_close(c->port);
		c->port = NULL;
	}
	c->node = c->number = c->rat_found = 0;
	c->refused = false;
}

static void
calls_forgotten(void)
{
	char line[VOICE_LINE];

	for (unsigned sim = 0; sim < SIMS; sim++) {
		for (unsigned id = 0; id < 8; id++) {
			struct voice_call *c = &voice_calls[sim][id];

			if (c->state != 0) {
				/* (as the modem's own last word of a call: state 9, ended; components/calls hangs up on it) */
				snprintf(line, sizeof(line), "C %u 9 %u %u %u -\n", id + (sim ? VOICE_SIM2_ID : 0), c->direction, c->type, c->mode);
				voice_put(line);
				tell("hakios: crash restart: SIM %u: call %u is over with the modem\n", sim + 1, id);
				c->state = 0;
			}
		}
		calling_on[sim] = false;
	}
	if (voice_audio_on[0] || voice_audio_on[1]) {
		voice_audio_on[0] = voice_audio_on[1] = false;
		hakios_adsp_voice(false);
	}
	voice_dial_id = -1;
	voice_test_call = 0;
}

static void
texts_forgotten(void)
{
	unsigned lost = 0;

	lck_mtx_lock(&sms_lock);
	for (unsigned i = 0; i < SMS_PENDING; i++) {
		if (sms_out[i].used) {
			sms_out[i].used = false;
			sms_send_failed++;      /* (Messages is told as after a refusal, and offers to send again) */
			lost++;
		}
	}
	lck_mtx_unlock(&sms_lock);
	if (lost != 0) {
		tell("hakios: crash restart: %u text(s) under way failed\n", lost);
	}
}

/* After the link and the questions have ended: every client closed and as before its first use. */
static void
clients_forgotten(void)
{
	static const struct hakios_nas_state none;

	nas_stop();                             /* NAS, the second SIM's, DSD, DMS, the slots' watch, our services */
	dms_node = dms_port_number = 0;
	if (dms2_port != NULL) {
		qrtr_close(dms2_port);
		dms2_port = NULL;
	}
	dms2_node = dms2_port_number = 0;
	if (dms2_step != 3) {
		dms2_step = 0;
	}
	sim_probe_close();
	wds_close();
	wds_handle = 0;
	wds_registered = false;
	apn_turn = apn_read = 0;
	apn_asked_at = 0;
	texts_forgotten();
	wms_close();
	for (unsigned i = 0; i < SIMS; i++) {
		probe_forgotten(imsa_probes[i]);
		probe_forgotten(voice_probes[i]);
		probe_forgotten(imss_clients[i]);
		probe_forgotten(nas_probes[i]);
		ims_lines[i].nd_want = ims_lines[i].nd_valid = ims_lines[i].na_pending = false;
	}
	voice_ims_registered = voice_ims2_registered = false;
	calls_forgotten();
	probe_forgotten(&loc_client);
	loc_unlock_tries = 0;
	loc_started = false;
	dsd_current = 0;
	/* (the states NAS told last, taken back as if it had said "not registered": the bars, the name, and that IMS is asked anew) */
	nas_boot_done = false;
	nas_changed(NULL, &none);
	if (dual_option()) {
		nas_sim2_changed(NULL, &none);
	}
	/* the second SIM's data comes as at boot: the first's session, then the switch (line_apply()) */
	data_line_now = 0;
	line_retry_at = 0;
}

/*
 * The modes iOS asked for, which the next modem does not know: it comes up in low power, with its default radio modes. In
 * airplane mode it is left there (step_nas()); mobile data off, and the choice of 4G or 5G, are applied again by nas_thread().
 */
static void
modes_forgotten(void)
{
	int want = cellular_mode_effective(cellular_mode);

	cellular_mode_applied = want == MODE_AIRPLANE ? MODE_AIRPLANE : 0;
	mode_retry_at = 0;
	data_restart = want == 0;
	cellular_rat_applied = cellular_rat >= 0 && cellular_rat != cellular_rat_default() ? -1 : cellular_rat;
}

/* QRTR's "bye" (Linux: net/qrtr/ns.c, ctrl_cmd_bye()): every service of the modem's told gone to whoever looked it up. */
static void
servers_gone(void)
{
	static struct { uint32_t service, instance, node, port; } gone[sizeof(qrtr_servers) / sizeof(qrtr_servers[0])];
	unsigned count = 0;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (qrtr_servers[i].there) {
			gone[count].service = qrtr_servers[i].service;
			gone[count].instance = qrtr_servers[i].instance;
			gone[count].node = qrtr_servers[i].node;
			gone[count++].port = qrtr_servers[i].port;
			qrtr_servers[i].there = false;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	lck_mtx_lock(&qrtr_calling);
	for (unsigned i = 0; i < count; i++) {
		qrtr_tell(gone[i].service, gone[i].instance, gone[i].node, gone[i].port, false);
	}
	lck_mtx_unlock(&qrtr_calling);
	printf("mpss: restart: %u services of the modem's are gone\n", count);
}

/* ---- 3: its SMP2P, answered while it starts --------------------------------------------------------------- */

static void
modem_listen_anew(void)
{
	struct smp2p ours;

	our_item = our_item_find();
	smp2p_agreed = smp2p_restart_acks = false;
	smp2p_restart_acked = our_item != 0 && smem_peek(our_item, &ours, sizeof(ours)) && (ours.flags & SMP2P_RESTART_ACK) != 0;
}

static void
modem_listen(void)
{
	struct smp2p words;

	doorbells();
	if (dsp_words(&words)) {
		dsp_listen(&words);
	}
}

/* ---- the whole of it ----------------------------------------------------------------------------------------- */

static bool
modem_restart_once(const char **why)
{
	struct smp2p words;

	lck_mtx_lock(&glink_lock);
	glink.stopping = true;                  /* (nothing waits for the dead modem any more) */
	lck_mtx_unlock(&glink_lock);
	nas_wanted = false;
	for (unsigned ms = 0; ms < 20000 && nas_runs; ms += 10) {
		sleep_ms(10);
	}
	if (nas_runs) {
		*why = "the thread of our questions does not end";
		return false;
	}
	modem_crash_told();
	link_wanted = false;
	for (unsigned ms = 0; ms < 20000 && link_runs; ms += 10) {
		sleep_ms(10);
	}
	if (link_runs) {
		*why = "the link's thread does not end";
		return false;
	}
	servers_gone();
	link_stop();
	clients_forgotten();

	if (!hakios_ipa_modem_crashed()) {
		*why = "the IPA is not to be cleaned up (it is stuck, or there is no data path)";
		return false;
	}
	if (restart_off) {
		*why = "the run ends";
		return false;
	}
	if (!hakios_modem_power_off()) {
		*why = "TrustZone did not shut the modem down: its memory is still its own";
		return false;
	}
	modem_listen_anew();
	if (!hakios_modem_power_on(modem_listen, &restart_off)) {
		*why = "the modem did not start";
		return false;
	}

	modes_forgotten();
	hakios_ipa_modem_started();
	hakios_cell_modem_restarted();
	modem_crash_shown = false;
	modem_dead = false;
	cellular_no_service = 0;                /* (iOS: searching; slot_watch() says so again if there is no card) */
	lck_mtx_lock(&glink_lock);
	glink.stopping = false;
	lck_mtx_unlock(&glink_lock);
	for (step = 8; step <= STEPS; step++) {
		bool done = modem_restart_steps[step - 1]();

		if (dsp_words(&words) && (dsp_state(&words) & DSP_FATAL)) {
			modem_dead = true;      /* (before the link's thread looked for the first time: it hears changes only) */
		}
		printf("mpss: restart: step %u: %s\n", step, done ? "done" : "FAILED");
		if (modem_dead || restart_off) {
			break;
		}
		if (!done && step < STEPS) {    /* (NAS not there in time is no failure: nas_thread() goes on with it) */
			lck_mtx_lock(&glink_lock);
			glink.stopping = true;
			lck_mtx_unlock(&glink_lock);
			modem_dead = true;
			(void)hakios_ipa_modem_crashed();
			(void)hakios_modem_power_off();
			*why = "the modem is up, and the link with it is not";
			return false;
		}
	}
	step = STEPS;
	if (restart_off) {
		*why = "the run ends";
		return false;
	}
	if (!modem_dead) {
		tell("hakios: crash restart: DONE: the modem is back (restart %u of at most %u): NAS %s, SIM 1 %s, SIM 2 %s, mobile data %s\n",
		    modem_restarts, modem_restart_limit, nas.connected ? "there" : "NOT THERE YET", cellular_registered ? "registered" :
		    "not registered yet", !dual_option() ? "not used" : cellular2_registered ? "registered" : "not registered yet",
		    cellular_data ? "up" : "not up yet");
	}
	return true;
}

static void
modem_restart_thread(__unused void *parameter, __unused wait_result_t result)
{
	const char *why = "?";

	/* (a crash while the first start's steps still run: they end by themselves, step_nas() at once) */
	for (unsigned ms = 0; ms < 150000 && !attach_over; ms += 100) {
		sleep_ms(100);
	}
	for (bool more = attach_over; more;) {
		modem_restarts++;
		tell("hakios: crash restart: %u of at most %u begins at %llu s (%s)\n", modem_restarts, modem_restart_limit,
		    now_us() / 1000000ull, restart_why);
		if (!modem_restart_once(&why)) {
			cellular_no_service = 1;
			cellular_registered = cellular_bars = cellular2_registered = cellular2_bars = 0;
			tell("hakios: crash restart: GIVEN UP: %s; no service until the next boot\n", why);
			if (hakios_modem_is_off()) {
				/* (surely off: its files' buffer is ours again, and the run's end does not shut it down twice) */
				rmtfs_share(false);
				dsp_started = false;
			}
			break;
		}
		lck_mtx_lock(&restart_lock);
		more = modem_dead && modem_restart_comes();
		restart_why = "it crashed again while it came up";
		if (!more) {
			nas_start();            /* (it says "no service" itself if the modem is dead) */
			restart_runs = false;
		}
		lck_mtx_unlock(&restart_lock);
		if (!more) {
			thread_terminate(current_thread());
			return;
		}
	}
	if (!attach_over) {
		tell("hakios: crash restart: GIVEN UP: the first start's steps do not end; no service until the next boot\n");
	}
	restart_runs = false;
	thread_terminate(current_thread());
}

/* From the link's thread, or the test: the modem is dead (modem_dead is set). Asked: it stopped by its word. */
static void
modem_restart_begin(const char *why, bool asked)
{
	thread_t thread;

	if (modem_restart_limit == 0) {
		return;
	}
	lck_mtx_lock(&restart_lock);
	if (restart_runs || restart_off) {
		/* (one runs already: it looks at modem_dead itself before it ends) */
	} else if (modem_restarts >= modem_restart_limit) {
		tell("hakios: crash restart: NOT DONE: %u restarts in this run already\n", modem_restarts);
	} else if (!asked && !modem_restart_unasked) {
		tell("hakios: crash restart: NOT DONE: the modem did not stop by its word (modem_again=1 allows a start after that)\n");
	} else {
		restart_runs = true;
		restart_why = why;
		if (kernel_thread_start(modem_restart_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			restart_runs = false;
		}
	}
	lck_mtx_unlock(&restart_lock);
}

/* The run ends: no restart begins any more, and one under way is waited for. False: it does not end, and the modem is its. */
static bool
modem_restart_over(void)
{
	if (modem_restart_limit == 0) {
		return true;
	}
	lck_mtx_lock(&restart_lock);
	restart_off = true;
	lck_mtx_unlock(&restart_lock);
	for (unsigned ms = 0; ms < 25000 && restart_runs; ms += 10) {
		sleep_ms(10);
	}
	return !restart_runs;
}

static void
modem_restart_test_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t seconds = (uint32_t)(uintptr_t)parameter;

	for (uint32_t ms = 0; ms < seconds * 1000 && !restart_off; ms += 100) {
		sleep_ms(100);
	}
	if (restart_off || modem_dead || restart_runs) {
		thread_terminate(current_thread());
		return;
	}
	tell("hakios: crash test: the modem is asked to stop (SMP2P \"stop\"), then taken for crashed (modem_restart_test=%u)\n", seconds);
	if (dsp_ask_to_stop(5000)) {
		modem_dead = true;
		modem_restart_begin("the test: it stopped when asked", true);
	} else {
		tell("hakios: crash test: NOT DONE: the modem did not acknowledge the stop\n");
	}
	thread_terminate(current_thread());
}

/* At the beginning of the attach: the boot-args. */
static void
modem_restart_arguments(void)
{
	PE_parse_boot_argn("modem_restart", &modem_restart_limit, sizeof(modem_restart_limit));
	if (modem_restart_limit > 3) {
		modem_restart_limit = 3;
	}
	modem_restart_unasked = option("modem_again");
	if (modem_restart_limit != 0) {
		tell("mpss: restart: a crashed modem is started again, at most %u times (modem_restart); %s\n", modem_restart_limit,
		    modem_restart_unasked ? "also one that did not stop by its word (modem_again=1)" :
		    "ONLY the test's: a real crash wants modem_again=1 too");
	}
}

/* At its end. */
static void
modem_restart_attached(void)
{
	uint32_t seconds = 0;
	thread_t thread;

	attach_over = true;
	PE_parse_boot_argn("modem_restart_test", &seconds, sizeof(seconds));
	if (modem_restart_limit != 0 && seconds != 0 && seconds <= 86400 &&
	    kernel_thread_start(modem_restart_test_thread, (void *)(uintptr_t)seconds, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

#endif /* HAKIOS_MPSS_RESTART_H */
