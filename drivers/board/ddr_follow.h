/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * (2026-12-24, boot-arg ddr_follow=N, off by default; never run on a phone) The memory's and the system cache's clock for what the
 * processors do. Android raises both with the cores' clocks and the bandwidth (qcom,memlat, qcom,bwmon-ddr); here nobody asks for the
 * processors: what the memory runs at is what the modem's start voted for good (0x400 on SH0 and MC0) and what display and GPU add.
 *
 *   ddr_follow=1    only read: the bandwidth and the memory's real clock, a line every 30 s
 *   ddr_follow=2    requests follow the work (ddr_follow_core.h)
 *   ddr_follow=3    always the highest, to compare with
 *
 * Requests go to the buses MC4 and SH5 through the application processor's "fast path" command slots (slot set 7: three active, two sleep,
 * two wake, then this one; qcom,tcs-config and qcom,dcvs-fp of this phone's own device tree, vendor_boot), which nobody else here uses.
 * RPMh takes the highest of all votes, so that a request only ever adds, and taken back everything is as before.
 *
 * juniorWee's y700-gen5-macos (SM8850P), BaldurPower/BaldurMemory.cpp and BaldurQcom/QcomRpmh.c, made C. Included by scmi_perf.c, whose
 * governors' looks it lives on.
 */
#ifndef HAKIOS_DDR_FOLLOW_H
#define HAKIOS_DDR_FOLLOW_H

#include "cmd_db.h"
#include "ddr_follow_core.h"
#include "rpmh_votes.h"

#define DDRF_COUNTER_PHYS       0x31091000UL    /* qcom,bwmon-ddr (bwmon5): MB that went to the memory, counted in 64 KiB */
#define DDRF_CLOCK_PHYS         0x310ba000UL    /* qcom,mccc: + 0x50 the memory clock's period in picoseconds */
#define DDRF_IRQ_ENABLE         0x0c
#define DDRF_ENABLE             0x10
#define DDRF_CLEAR              0x14
#define DDRF_WINDOW             0x20
#define DDRF_BYTES              0x38
/* the slot set's registers as the sequencer's version 3 has them (board/rpmh.h, RPMH_LAYOUT_V3) */
#define DDRF_SLOT(tcs)          ((tcs) + 7 * 0x2a0)
#define DDRF_WAIT               0x20
#define DDRF_CONTROL            0x24
#define DDRF_STATUS             0x28            /* bit 0: idle */
#define DDRF_CMD_ENABLE         0x2c
#define DDRF_CMD(n)             (0x34 + 24 * (n))
#define DDRF_IRQ_CLEAR          0x08            /* (of the sequencer's first slot set: a bit per set) */

static uint32_t ddrf_mode, ddrf_sent, ddrf_requests, ddrf_waited;
static vm_offset_t ddrf_tcs, ddrf_counter, ddrf_clock;
static uint32_t ddrf_address[2], ddrf_unit[2], ddrf_width[2];   /* MC4, SH5 */
static struct ddr_governor ddrf_governor;
static volatile uint32_t ddrf_prime_mhz, ddrf_prime_busy;
static volatile bool ddrf_ready;
static struct { uint64_t since, last, mb, rungs, mhz; uint32_t looks, most, clocks; } ddrf_told;

static uint32_t
ddrf_rd(vm_offset_t a)
{
	return *(volatile uint32_t *)a;
}

static void
ddrf_wr(vm_offset_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
#if defined(__arm64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

static uint32_t
ddrf_mhz(void)
{
	uint32_t period = ddrf_rd(ddrf_clock + 0x50);

	return period > 100 && period < 100000 ? 1000000 / period : 0;
}

static bool
ddrf_idle(void)
{
	return (ddrf_rd(DDRF_SLOT(ddrf_tcs) + DDRF_STATUS) & 1) != 0;
}

/* Both buses in one request, not waited for: the next one looks whether the slot is free again. false: it is not; ask later. */
static bool
ddrf_ask(uint32_t rung)
{
	const vm_offset_t slot = DDRF_SLOT(ddrf_tcs);
	const uint32_t khz[2] = { ddr_rungs[rung].memory, ddr_rungs[rung].cache };
	uint32_t vote;

	if (!ddrf_idle()) {
		ddrf_waited++;
		return false;
	}
	ddrf_wr(slot + DDRF_CONTROL, 0);
	ddrf_wr(ddrf_tcs + DDRF_IRQ_CLEAR, 1u << 7);
	for (unsigned i = 0; i < 2; i++) {
		ddrf_wr(slot + DDRF_CMD(i), 0x10108);           /* four bytes, a write, its answer wanted */
		ddrf_wr(slot + DDRF_CMD(i) + 4, ddrf_address[i]);
		vote = ddr_bcm_vote(khz[i], ddrf_unit[i], ddrf_width[i]);
		ddrf_wr(slot + DDRF_CMD(i) + 8, vote);
		hakios_vote_note(ddrf_address[i], vote);
	}
	ddrf_wr(slot + DDRF_WAIT, 3);
	ddrf_wr(slot + DDRF_CMD_ENABLE, 3);
	ddrf_wr(slot + DDRF_CONTROL, 1u << 16);
	ddrf_wr(slot + DDRF_CONTROL, 1u << 16 | 1u << 24);
	ddrf_sent = rung;
	ddrf_requests++;
	return true;
}

static bool
ddrf_ask_and_wait(uint32_t rung)
{
	if (!ddrf_ask(rung)) {
		return false;
	}
	for (unsigned i = 0; i < 500 && !ddrf_idle(); i++) {
		delay(10);
	}
	return ddrf_idle();
}

/* a bus's address, unit and width out of the command database */
static bool
ddrf_bus(const struct cmd_db_header *db, uint32_t size, const char *name, unsigned i)
{
	unsigned slave = 0, length = 0;
	const struct cmd_db_entry *e = hakios_cmd_db_find(db, size, name, CMD_DB_BCM, &slave);
	const uint8_t *data = e != NULL ? hakios_cmd_db_data(db, size, slave, e, &length) : NULL;

	if (data == NULL || length < 6) {
		return false;
	}
	ddrf_address[i] = e->address;
	ddrf_unit[i] = (uint32_t)data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
	ddrf_width[i] = (uint32_t)data[4] | (uint32_t)data[5] << 8;
	return ddrf_address[i] != 0 && ddrf_unit[i] != 0 && ddrf_width[i] != 0;
}

/* thread context, once, before the governors begin */
static void
ddrf_start(void)
{
	const struct hakios_board *b = hakios_board();
	vm_offset_t rsc;
	bool known, up, back;
	uint32_t was, high;

	(void)PE_parse_boot_argn("ddr_follow", &ddrf_mode, sizeof(ddrf_mode));
	if (ddrf_mode == 0) {
		return;
	}
	if (b->rpmh.cmd_db == 0 || b->rpmh.rsc != 0x18920000 || b->rpmh.tcs_offset != 0xd00) {
		hakios_say("ddr-follow: not the SoC this was written for: nothing read\n");
		ddrf_mode = 0;
		return;
	}
	rsc = ml_io_map(b->rpmh.rsc, 0x10000);
	ddrf_tcs = rsc + b->rpmh.tcs_offset;
	ddrf_counter = ml_io_map(DDRF_COUNTER_PHYS, 0x1000);
	ddrf_clock = ml_io_map(DDRF_CLOCK_PHYS, 0x1000);
	{
		const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);

		known = ddrf_bus(db, b->rpmh.cmd_db_size, "MC4", 0) && ddrf_bus(db, b->rpmh.cmd_db_size, "SH5", 1);
	}
	known = known && (ddrf_rd(rsc) >> 16 & 0xff) >= 3;
	ddrf_wr(ddrf_counter + DDRF_IRQ_ENABLE, 0);
	ddrf_wr(ddrf_counter + DDRF_ENABLE, 0);
	ddrf_wr(ddrf_counter + DDRF_CLEAR, 1);
	ddrf_wr(ddrf_counter + DDRF_CLEAR, 0);
	ddrf_wr(ddrf_counter + DDRF_WINDOW, 0xffffff);          /* 0.87 s of its 19.2 MHz clock: longer than a look */
	ddrf_wr(ddrf_counter + DDRF_ENABLE, 1);
	hakios_say("ddr-follow: MC4 %#x unit %u width %u, SH5 %#x unit %u width %u; the slot is %s; the memory runs at %u MHz\n",
	    ddrf_address[0], ddrf_unit[0], ddrf_width[0], ddrf_address[1], ddrf_unit[1], ddrf_width[1], ddrf_idle() ? "free" : "BUSY",
	    ddrf_mhz());
	if (ddrf_mode > 1 && (!known || !ddrf_idle())) {
		hakios_say("ddr-follow: no requests: %s\n", known ? "the slot is not free" : "the command database or the sequencer is not as expected");
		ddrf_mode = 1;
	}
	if (ddrf_mode > 1) {                                    /* does the memory follow? then back */
		was = ddrf_mhz();
		up = ddrf_ask_and_wait(DDR_TOP);
		delay_for_interval(5, NSEC_PER_MSEC);
		high = ddrf_mhz();
		back = ddrf_ask_and_wait(0);
		delay_for_interval(5, NSEC_PER_MSEC);
		hakios_say("ddr-follow: tried: %u MHz; the highest asked for (%s): %u MHz; taken back (%s): %u MHz\n", was,
		    up ? "answered" : "NO ANSWER", high, back ? "answered" : "NO ANSWER", ddrf_mhz());
		if (!up || !back) {
			ddrf_mode = 1;
		}
	}
	ddrf_ready = true;
}

/* a governor's look at its cores: the prime ones' is kept, the main ones' decides */
static void
ddrf_look(bool prime, uint32_t khz, uint32_t busy, uint64_t touch_ms, uint32_t guard)
{
	extern uint32_t hakios_backlight_power(void);
	uint64_t now, ns, told;
	uint32_t want, clock, bandwidth = DDR_UNKNOWN;
	struct ddr_look l;

	if (!ddrf_ready) {
		return;
	}
	if (prime) {
		ddrf_prime_mhz = khz / 1000;
		ddrf_prime_busy = busy;
		return;
	}
	now = mach_absolute_time();
	absolutetime_to_nanoseconds(now - ddrf_told.last, &ns);
	{
		const uint32_t units = ddrf_rd(ddrf_counter + DDRF_BYTES);

		ddrf_wr(ddrf_counter + DDRF_CLEAR, 1);
		ddrf_wr(ddrf_counter + DDRF_CLEAR, 0);          /* (it does not clear itself on every chip) */
		if (ddrf_told.last != 0 && ns > NSEC_PER_MSEC && ns < 500 * NSEC_PER_MSEC) {
			bandwidth = (uint32_t)((uint64_t)units * 65536 * 1000 / ns);
		}
	}
	ddrf_told.last = now;
	l = (struct ddr_look){ { khz / 1000, ddrf_prime_mhz }, { busy, ddrf_prime_busy }, bandwidth, hakios_backlight_power() != 0,
		touch_ms < 1000, touch_ms < 3000, guard >= 3 };
	want = ddr_next(&ddrf_governor, &l);
	want = ddrf_mode == 3 ? DDR_TOP : ddrf_mode == 2 ? want : 0;
	if (want != ddrf_sent) {
		(void)ddrf_ask(want);
	}
	if (ddrf_told.since == 0) {
		ddrf_told.since = now;
	}
	ddrf_told.looks++;
	ddrf_told.rungs += ddrf_sent;
	if (bandwidth != DDR_UNKNOWN) {
		ddrf_told.mb += bandwidth;
		ddrf_told.most = MAX(ddrf_told.most, bandwidth);
	}
	if (ddrf_told.looks % 8 == 0 && (clock = ddrf_mhz()) != 0) {
		ddrf_told.mhz += clock;
		ddrf_told.clocks++;
	}
	absolutetime_to_nanoseconds(now - ddrf_told.since, &told);
	if (told >= 30 * NSEC_PER_SEC) {
		hakios_say("ddr-follow: %s: %llu MB/s, %u at most; rung %llu of %u, the memory at %llu MHz; %u requests, %u put off\n",
		    ddrf_mode == 3 ? "at the highest" : ddrf_mode == 2 ? "by the work" : "nothing asked for",
		    ddrf_told.mb / ddrf_told.looks, ddrf_told.most, ddrf_told.rungs / ddrf_told.looks, DDR_TOP,
		    ddrf_told.clocks != 0 ? ddrf_told.mhz / ddrf_told.clocks : 0, ddrf_requests, ddrf_waited);
		memset(&ddrf_told, 0, sizeof(ddrf_told));
		ddrf_told.last = now;
		ddrf_requests = ddrf_waited = 0;
	}
}

/* (the run's end, interrupts off) nothing asked for any more */
static void
ddrf_quiesce(void)
{
	if (ddrf_ready && ddrf_sent != 0) {
		ddrf_ready = false;
		for (unsigned i = 0; i < 500 && !ddrf_idle(); i++) {
			delay(10);
		}
		(void)ddrf_ask_and_wait(0);
	}
}

#endif /* HAKIOS_DDR_FOLLOW_H */
