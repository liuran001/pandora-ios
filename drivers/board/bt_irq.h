/*
 * (2026-12-24, boot-arg bt_irq=1, off by default; never run on a phone) Bluetooth's thread sleeps until the UART has something.
 *
 * Without it bt_host.c looks at the receive FIFO every 3 ms while packets come and 25 times a second all day. The serial engine (GENI) can
 * say so itself: its secondary sequencer's interrupt comes when the FIFO is nearly full or the line has been quiet for a moment after
 * bytes came (S_RX_FIFO_WATERMARK, S_RX_FIFO_LAST; Linux qcom_geni_serial.c). The driver has them latched already and reads them itself; the
 * one new thing is that they reach the interrupt controller, and only while the thread sleeps: SE_IRQ_EN's bit for the secondary
 * sequencer is set before the sleep and taken away by the interrupt, so that a busy line interrupts once a turn.
 *
 * The line: this phone's own device tree, qcom,qup_uart@1994000: interrupts-extended GIC SPI 0x24b, level, high (vendor_boot; beside it GPIO
 * 27, RX itself, which wakes a processor asleep; not used here). Falls back to looking by itself: irq_wait.h.
 *
 * Included by bt_uart.c, after SE(), rd() and wr() are there.
 */
#ifndef HAKIOS_BT_IRQ_H
#define HAKIOS_BT_IRQ_H

#include "board.h"
#include "irq_wait.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_route_boot(uint32_t intid);

#define BT_IRQ_ENGINE           0x01994000u
#define BT_IRQ_INTID            (32u + 0x24bu)
#define BT_IRQ_SLOW_MS          250u            /* the slow look: bytes wait in the FIFO, and RTS holds the controller back */
#define GENI_SE_IRQ_EN          0xe1c           /* which of the engine's interrupts reach the line */
#define GENI_SE_IRQ_S           (1u << 3)       /* the secondary sequencer's: receiving */
#define GENI_S_IRQ_STATUS       0x640
#define GENI_RX_FIFO_STATUS     0x804

static struct hakios_irq_source bt_irq = { .name = "Bluetooth" };
static struct hakios_irq_storm bt_irq_storm;
static volatile bool bt_irq_on;                 /* the interrupt may touch the engine: its clocks are on */

static void
bt_irq_settle(void)
{
#if defined(__arm64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

static void
bt_interrupt(__unused void *context, uint32_t intid)
{
	if (!bt_irq_on) {
		gic_v3_spi_mask(intid);
		return;
	}
	if (hakios_irq_storms(&bt_irq_storm)) {
		gic_v3_spi_mask(intid);
		hakios_irq_fall(&bt_irq, "a storm: more than 2000 of the UART's interrupts in 100 ms; masked");
		return;
	}
	wr(SE(GENI_SE_IRQ_EN), 0);              /* (the cause stays latched: the thread reads and clears it, as it always has) */
	(void)rd(SE(GENI_SE_IRQ_EN));
	bt_irq_settle();
	hakios_irq_rang(&bt_irq);
}

/* the controller is up and nothing waits for it any more: from now on the thread may sleep */
static void
bt_irq_start(uint32_t engine)
{
	uint32_t on = 0, slow;
	kern_return_t error;

	if (!PE_parse_boot_argn("bt_irq", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (engine != BT_IRQ_ENGINE || !hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		hakios_say("bt-uart: bt_irq=1: this engine's interrupt is not known: looked for as before\n");
		return;
	}
	wr(SE(GENI_SE_IRQ_EN), 0);
	bt_irq_settle();
	bt_irq_on = true;
	error = gic_v3_spi_attach(BT_IRQ_INTID, false, bt_interrupt, NULL);
	if (error != KERN_SUCCESS) {
		bt_irq_on = false;
		hakios_say("bt-uart: bt_irq=1: interrupt %u could not be attached (%d): looked for as before\n", BT_IRQ_INTID, error);
		return;
	}
	gic_v3_spi_route_boot(BT_IRQ_INTID);
	hakios_irq_source_start(&bt_irq);
	if (!PE_parse_boot_argn("irq_slow_ms", &slow, sizeof(slow))) {
		bt_irq.slow_ms = BT_IRQ_SLOW_MS;
	}
	hakios_say("bt-uart: bt_irq=1: the UART's interrupt (%u) is attached\n", BT_IRQ_INTID);
}

/* before the engine's clocks go (any context, the other processors stopped or not) */
static void
bt_irq_stop(void)
{
	if (bt_irq_on) {
		bt_irq_on = false;
		gic_v3_spi_mask(BT_IRQ_INTID);
		hakios_irq_source_stop(&bt_irq);
	}
}

static bool
bt_irq_words(void)
{
	return (rd(SE(GENI_RX_FIFO_STATUS)) & 0x1ffffff) != 0;
}

/*
 * The thread's sleep between two looks. false: there is no interrupt, nothing was slept, it does as before. KEPT: bytes taken out of the
 * FIFO already wait to be read. Armed first and looked at after: what comes before the arming is seen here, what comes after it rings.
 */
static bool
bt_irq_sleep(bool kept)
{
	if (!hakios_irq_live(&bt_irq)) {
		hakios_irq_looked(&bt_irq);
		return false;
	}
	if (kept) {
		return true;
	}
	wr(SE(GENI_SE_IRQ_EN), GENI_SE_IRQ_S);
	bt_irq_settle();
	if (!bt_irq_words()) {
		hakios_irq_wait(&bt_irq, 0, bt_irq_words);
	}
	return true;
}

#endif /* HAKIOS_BT_IRQ_H */
