/*
 * The SM8850's processors ring each other through IPCC, and every message of the audio DSP's, the modem's, the SoCCP's and the
 * always-on processor's comes with a ring. The drivers have looked at the shared memory every one to five milliseconds
 * instead. With irq_ipcc=1 (off by default; without it nothing here is mapped, written or attached) IPCC's interrupt wakes
 * them: sm8850_dsp.c's and mpss.c's link threads, the waits for the always-on processor's mailbox, and -- offered, not used
 * yet -- the battery's thread (a struct hakios_ipcc_client of client 13, signal 0).
 *
 * Origin: UniXNU-iceland (mzakamin-hub, a059578), drivers/xnu/bsd/dev/hakios_iceland_ipcc.c, run on an SM8850 tablet, itself
 * after UniXNU-sheng 9a69dc2 package/AdspProbe.cpp (BSD-2-Clause-Patent): the handler that reads RECV_ID until nobody is named
 * and clears each, the order at the start (clear, attach, enable), the guard against a storm. New here: the clients in a table
 * (theirs has no modem), each with a guard of its own against missed rings (irq_wait.c).
 *
 * The block and its line: qcom,ipcc@1106000, interrupts <0 0xf6 4> in the phone's vendor tree: SPI 246, level, high. The
 * registers: Linux's drivers/mailbox/qcom-ipcc.c (board/ipc.h).
 *
 * The handler takes no lock and says nothing. A ring of a client nobody listens for is cleared and counted: the line is a level
 * and would not fall otherwise, and no driver of this SoC's waits for another's ring.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "board.h"
#include "ipc.h"
#include "ipcc_irq.h"
#include "log.h"
#include "mmio.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_route_boot(uint32_t intid);

#define IPCC_PHYS       0x01106000UL
#define IPCC_INTID      (32u + 246u)
#define IPCC_CLIENTS    6

static vm_offset_t ipcc_block;
static struct hakios_ipcc_client *volatile ipcc_clients[IPCC_CLIENTS];
static struct hakios_irq_storm ipcc_storm;
static volatile uint32_t ipcc_state;            /* 0: not tried; 1: being tried; 2: live; 3: not to be had, or given up */
static volatile uint32_t ipcc_entries, ipcc_empty, ipcc_others, ipcc_other_last;

static void
ipcc_settle(void)
{
#if defined(__arm64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

static void
ipcc_interrupt(__unused void *context, uint32_t intid)
{
	uint32_t woken = 0, heard = 0;

	ipcc_entries++;
	if (hakios_irq_storms(&ipcc_storm)) {
		gic_v3_spi_mask(intid);
		os_atomic_store(&ipcc_state, 3u, release);
		for (unsigned c = 0; c < IPCC_CLIENTS; c++) {
			struct hakios_ipcc_client *client = ipcc_clients[c];

			if (client != NULL) {
				hakios_irq_fall(&client->irq, "a storm: more than 2000 of IPCC's interrupts in 100 ms; masked");
			}
		}
		return;
	}
	for (; heard < 32; heard++) {
		const uint32_t who = rd(ipcc_block + IPCC_RECEIVED), signal = who & 0xffff;
		bool known = false;

		if (who == IPCC_NOBODY) {
			break;
		}
		wr(ipcc_block + IPCC_CLEAR, who);
		for (unsigned c = 0; c < IPCC_CLIENTS && !known; c++) {
			struct hakios_ipcc_client *client = ipcc_clients[c];

			if (client != NULL && client->client == who >> 16 && signal < 32 && (client->signals & (1u << signal))) {
				if (signal < sizeof(client->rung) / sizeof(client->rung[0])) {
					client->rung[signal]++;
				}
				woken |= 1u << c;
				known = true;
			}
		}
		if (!known) {
			ipcc_others++;
			ipcc_other_last = who;
		}
	}
	ipcc_empty += heard == 0;
	ipcc_settle();          /* (the clears are there before the interrupt is ended: else it comes again for nothing) */
	for (unsigned c = 0; c < IPCC_CLIENTS; c++) {
		struct hakios_ipcc_client *client = ipcc_clients[c];

		if ((woken & (1u << c)) && client != NULL) {
			hakios_irq_rang(&client->irq);
		}
	}
}

bool
hakios_ipcc_line_live(void)
{
	return ipcc_state == 2;
}

/* The block mapped and the line attached, once. */
static bool
ipcc_line(void)
{
	uint32_t on = 0;
	kern_return_t error;

	if (!PE_parse_boot_argn("irq_ipcc", &on, sizeof(on)) || on == 0 || !hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		return false;
	}
	if (!os_atomic_cmpxchg(&ipcc_state, 0u, 1u, acq_rel)) {
		while (ipcc_state == 1) {
			delay_for_interval(1, NSEC_PER_MSEC);   /* (the other link's thread is at it) */
		}
		return ipcc_state == 2;
	}
	ipcc_block = ml_io_map(IPCC_PHYS, 0x1000);
	/* (live before the attach: what the boot loader left ringing comes at once) */
	os_atomic_store(&ipcc_state, ipcc_block != 0 ? 2u : 3u, release);
	if (ipcc_block == 0) {
		hakios_say("ipcc: irq_ipcc=1: the doorbells cannot be mapped: looked for as before\n");
		return false;
	}
	error = gic_v3_spi_attach(IPCC_INTID, false, ipcc_interrupt, NULL);
	if (error != KERN_SUCCESS) {
		os_atomic_store(&ipcc_state, 3u, release);
		hakios_say("ipcc: irq_ipcc=1: interrupt %u could not be attached (%d): looked for as before\n", IPCC_INTID, error);
		return false;
	}
	gic_v3_spi_route_boot(IPCC_INTID);
	hakios_say("ipcc: irq_ipcc=1: the doorbells' interrupt (%u) is attached\n", IPCC_INTID);
	return ipcc_state == 2;
}

bool
hakios_ipcc_listen(struct hakios_ipcc_client *client)
{
	bool there = false;

	if (!ipcc_line()) {
		return false;
	}
	for (unsigned c = 0; c < IPCC_CLIENTS && !there; c++) {
		there = ipcc_clients[c] == client;
	}
	hakios_irq_source_start(&client->irq);
	for (unsigned c = 0; c < IPCC_CLIENTS && !there; c++) {
		there = os_atomic_cmpxchg(&ipcc_clients[c], (struct hakios_ipcc_client *)NULL, client, acq_rel);
	}
	if (!there) {
		hakios_irq_source_stop(&client->irq);
		hakios_say("ipcc: no room for %s: looked for as before\n", client->irq.name);
		return false;
	}
	for (unsigned signal = 0; signal < 32; signal++) {
		if (client->signals & (1u << signal)) {
			wr(ipcc_block + IPCC_ENABLE, client->client << 16 | signal);
		}
	}
	ipcc_settle();
	if (ipcc_state != 2) {                          /* (a storm meanwhile) */
		hakios_irq_fall(&client->irq, "IPCC's interrupt has been given up");
		return false;
	}
	hakios_say("ipcc: %s (client %u, signals %#x) wakes its thread; a slow look every %u ms; until now %u interrupts, %u for "
	    "nobody here (the last %#x), %u empty\n", client->irq.name, client->client, client->signals, client->irq.slow_ms,
	    ipcc_entries, ipcc_others, ipcc_other_last, ipcc_empty);
	return true;
}

static struct hakios_ipcc_client ipcc_aop = {
	.irq = { .name = "always-on processor" }, .client = HAKIOS_IPCC_AOP, .signals = 1u << HAKIOS_IPCC_SIG_GLINK,
};

bool
hakios_ipcc_aop_wait(uint32_t ms)
{
	static bool tried;                      /* (under the mailbox's lock, as all of this) */

	if (!tried) {
		tried = true;
		(void)hakios_ipcc_listen(&ipcc_aop);
	}
	if (!hakios_irq_live(&ipcc_aop.irq) || !ml_get_interrupts_enabled()) {
		return false;
	}
	hakios_irq_wait(&ipcc_aop.irq, ms, NULL);
	return true;
}
