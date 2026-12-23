/*
 * The doorbells of the SM8850's processors (IPCC) as an interrupt: boot-arg irq_ipcc=1, off by default. See ipcc_irq.c.
 */
#ifndef HAKIOS_IPCC_IRQ_H
#define HAKIOS_IPCC_IRQ_H

#include "irq_wait.h"

/*
 * Clients and signals as the Xiaomi 17 Pro's own device tree has them (its vendor tree, "Pandora based on SM8850": the
 * mboxes and interrupts, both the same pair, of remoteproc-soccp / -adsp / -mss's glink-edge, qcom,smp2p-*, and
 * power-controller@c300000).
 */
#define HAKIOS_IPCC_AOP         0u              /* signal 0: its mailbox (QMP) */
#define HAKIOS_IPCC_MPSS        2u              /* signals 0 and 2 */
#define HAKIOS_IPCC_LPASS       3u              /* signals 0 and 2 */
#define HAKIOS_IPCC_SOCCP       13u             /* signals 0 and 2 */
#define HAKIOS_IPCC_SIG_GLINK   0u
#define HAKIOS_IPCC_SIG_SMP2P   2u

struct hakios_ipcc_client {
	struct hakios_irq_source irq;   /* .name is the driver's */
	uint32_t client;                /* HAKIOS_IPCC_* */
	uint32_t signals;               /* a bit for each that is listened for */
	volatile uint32_t rung[4];      /* rings by signal, heard and cleared by the interrupt */
};

/*
 * From now on the interrupt hears and clears this client's rings and wakes whoever waits on client->irq. false: there is no
 * such interrupt (irq_ipcc=0, another SoC, it could not be had), nothing was touched, and the driver looks as it always has.
 * Thread context. The client is a static: once listened for it is known for good.
 */
bool hakios_ipcc_listen(struct hakios_ipcc_client *client);
/* The interrupt clears the rings: a driver that reads IPCC's "received" itself leaves that alone while this holds. */
bool hakios_ipcc_line_live(void);
/* The always-on processor's mailbox: a sleep until it rings, or ms. false: no interrupt, nothing slept. Under the mailbox's lock. */
bool hakios_ipcc_aop_wait(uint32_t ms);

#endif /* HAKIOS_IPCC_IRQ_H */
