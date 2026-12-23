/*
 * wifi_irq=1: the Wi-Fi's MSIs raise an interrupt.
 *
 * The radio's MSI capability points at a word of our own memory, which nobody reads: pk.c looks at the rings every millisecond.
 * The controller (DesignWare) has a receiver for MSIs of its own. Given that same address, it takes those writes itself: bit
 * <data> of its status is set and the controller's line "msi0" is up while an unmasked bit is. Nothing changes for the radio.
 *
 * Origin: UniXNU-iceland (mzakamin-hub, a059578), drivers/xnu/bsd/dev/hakios_iceland_pcie.c hakios_iceland_pcie_imsi_*, run on an
 * SM8850 tablet, itself after UniXNU-sheng 9a69dc2 package/WifiProbe.cpp (BSD-2-Clause-Patent): the receiver's address is the one
 * the radio already has; a receiver found running is not ours; every write is read back; the interrupt masks the receiver and the
 * thread unmasks it before it sleeps, so that a busy radio interrupts once a turn. The other way (hackios-xnu-kernel, 8df78e8,
 * dev/annibale/annibale_lx.c: the interrupt controller's ITS, as the vendor's tree has it) needs LPIs, which our GIC driver has not.
 *
 * The registers: Linux's pcie-designware.h (PCIE_MSI_ADDR_LO 0x820 ... INTR0_STATUS 0x830, write one to clear). The line: Linux's
 * kaanapali.dtsi, pcie@1c00000, interrupt-names "msi0": SPI 141, level, high (the phone's own tree names only the ITS).
 * New here: PARF_INT_ALL_MASK. pcie.c writes 0 to it as the link comes up, and its bits 30:23 let the eight MSI lines through
 * (Linux ba4a2e2317b9, "PCI: qcom: Enable MSI interrupts together with Link up": PARF_INT_MSI_DEV_0_7); on some of these SoCs no
 * MSI arrives without them.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <sys/systm.h>

#include "log.h"
#include "mmio.h"
#include "pcie_msi.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern void gic_v3_spi_route_boot(uint32_t intid);

#define MSI_INTID               (32u + 141u)
#define DBI_MSI_ADDRESS_LO      0x820
#define DBI_MSI_ADDRESS_HI      0x824
#define DBI_MSI_ENABLE          0x828
#define DBI_MSI_MASK            0x82c
#define DBI_MSI_STATUS          0x830
#define PARF_INT_ALL_MASK       0x22c
#define PARF_INT_MSI            0x7f800000u             /* bits 30:23: msi0 to msi7 */
#define MSI_BITS                ((1u << HAKIOS_PCIE_MSIS) - 1)

static struct {
	vm_offset_t dbi, parf;
	struct hakios_pcie_msi *who;
	uint32_t lo, hi, enable, mask, parf_mask;       /* as found */
	struct hakios_irq_storm storm;
} msi;
static volatile bool msi_live;                          /* the interrupt may touch the controller */

static void
msi_settle(void)
{
#if defined(__arm64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

static void
msi_interrupt(__unused void *context, uint32_t intid)
{
	uint32_t status;

	if (!msi_live) {
		gic_v3_spi_mask(intid);
		return;
	}
	if (hakios_irq_storms(&msi.storm)) {
		gic_v3_spi_mask(intid);
		hakios_irq_fall(&msi.who->irq, "a storm: more than 2000 of the PCIe controller's interrupts in 100 ms; masked");
		return;
	}
	status = rd(msi.dbi + DBI_MSI_STATUS);
	if (status == 0xffffffffu) {
		gic_v3_spi_mask(intid);
		hakios_irq_fall(&msi.who->irq, "the PCIe controller does not answer; masked");
		return;
	}
	status &= MSI_BITS;
	if (status == 0) {
		return;
	}
	/* (masked first: an MSI that comes now is kept in the status, and raises the line when the thread unmasks) */
	wr(msi.dbi + DBI_MSI_MASK, 0xffffffffu);
	wr(msi.dbi + DBI_MSI_STATUS, status);
	(void)rd(msi.dbi + DBI_MSI_STATUS);             /* (the clear is there before the interrupt is ended) */
	msi_settle();
	for (unsigned v = 0; v < HAKIOS_PCIE_MSIS; v++) {
		msi.who->rung[v] += (status >> v) & 1;
	}
	hakios_irq_rang(&msi.who->irq);
}

bool
hakios_pcie_msi_missed(struct hakios_pcie_msi *who, const bool work[HAKIOS_PCIE_MSIS])
{
	bool any = false;

	for (unsigned v = 0; v < HAKIOS_PCIE_MSIS; v++) {
		const uint32_t rung = who->rung[v];

		if (who->rung_seen[v] != rung) {
			who->rung_seen[v] = rung;
			who->missed[v] = 0;
		}
		if (work[v]) {
			any = true;
			if (++who->missed[v] == HAKIOS_IRQ_MISSES) {
				hakios_say("pcie: wifi_irq: vector %u does not ring for its ring (3 messages, 4 received, 5 sent, 6 the rest; so far "
				    "%u, %u, %u, %u)\n", v, who->rung[3], who->rung[4], who->rung[5], who->rung[6]);
				hakios_irq_fall(&who->irq, "one of the radio's rings does not interrupt");
			}
		}
	}
	return any;
}

static void
msi_restore(void)
{
	wr(msi.dbi + DBI_MSI_MASK, 0xffffffffu);
	wr(msi.dbi + DBI_MSI_ENABLE, msi.enable);
	wr(msi.dbi + DBI_MSI_STATUS, 0xffffffffu);
	wr(msi.dbi + DBI_MSI_ADDRESS_LO, msi.lo);
	wr(msi.dbi + DBI_MSI_ADDRESS_HI, msi.hi);
	wr(msi.dbi + DBI_MSI_MASK, msi.mask);
	wr(msi.parf + PARF_INT_ALL_MASK, msi.parf_mask);
	msi_settle();
}

bool
hakios_pcie_msi_listening(void)
{
	return msi_live;
}

void
hakios_pcie_msi_rearm(void)
{
	if (msi_live) {
		wr(msi.dbi + DBI_MSI_MASK, ~MSI_BITS);
		msi_settle();
	}
}

void
hakios_pcie_msi_leave(void)
{
	if (!msi_live) {
		return;
	}
	msi_live = false;
	msi_settle();
	gic_v3_spi_detach(MSI_INTID);                   /* (no handler of it runs when this returns) */
	msi_restore();
	hakios_irq_source_stop(&msi.who->irq);
	hakios_say("pcie: wifi_irq: the MSI receiver is off, as it was found\n");
}

bool
hakios_pcie_msi_listen(vm_offset_t dbi, vm_offset_t parf, uint32_t address, struct hakios_pcie_msi *who)
{
	uint32_t enable, mask, lo;
	kern_return_t error;

	if (msi_live || dbi == 0 || parf == 0 || address == 0 || (address & 3) != 0) {
		return false;
	}
	lo = rd(dbi + DBI_MSI_ADDRESS_LO);
	enable = rd(dbi + DBI_MSI_ENABLE);
	mask = rd(dbi + DBI_MSI_MASK);
	if ((enable == 0xffffffffu && mask == 0xffffffffu && lo == 0xffffffffu) || (enable & ~mask) != 0) {
		hakios_say("pcie: wifi_irq: the MSI receiver is %s (enable %#x mask %#x address %#x): left alone, the rings looked at as "
		    "before\n", lo == 0xffffffffu ? "not there" : "somebody's", enable, mask, lo);
		return false;
	}
	msi.dbi = dbi;
	msi.parf = parf;
	msi.who = who;
	msi.lo = lo;
	msi.hi = rd(dbi + DBI_MSI_ADDRESS_HI);
	msi.enable = enable;
	msi.mask = mask;
	msi.parf_mask = rd(parf + PARF_INT_ALL_MASK);
	msi.storm.count = 0;
	wr(dbi + DBI_MSI_MASK, 0xffffffffu);
	wr(dbi + DBI_MSI_ENABLE, 0);
	wr(dbi + DBI_MSI_ADDRESS_LO, address);
	wr(dbi + DBI_MSI_ADDRESS_HI, 0);
	wr(dbi + DBI_MSI_STATUS, 0xffffffffu);
	wr(dbi + DBI_MSI_ENABLE, MSI_BITS);
	wr(parf + PARF_INT_ALL_MASK, msi.parf_mask | PARF_INT_MSI);
	msi_settle();
	if (rd(dbi + DBI_MSI_MASK) != 0xffffffffu || rd(dbi + DBI_MSI_ENABLE) != MSI_BITS || rd(dbi + DBI_MSI_ADDRESS_LO) != address ||
	    rd(dbi + DBI_MSI_ADDRESS_HI) != 0 || (rd(parf + PARF_INT_ALL_MASK) & PARF_INT_MSI) != PARF_INT_MSI) {
		hakios_say("pcie: wifi_irq: the MSI receiver does not keep what is written (enable %#x mask %#x address %#x, PARF's mask %#x): "
		    "put back, the rings looked at as before\n", rd(dbi + DBI_MSI_ENABLE), rd(dbi + DBI_MSI_MASK),
		    rd(dbi + DBI_MSI_ADDRESS_LO), rd(parf + PARF_INT_ALL_MASK));
		msi_restore();
		return false;
	}
	hakios_irq_source_start(&who->irq);
	msi_live = true;
	msi_settle();
	error = gic_v3_spi_attach(MSI_INTID, false, msi_interrupt, NULL);
	if (error != KERN_SUCCESS) {
		msi_live = false;
		msi_restore();
		hakios_irq_source_stop(&who->irq);
		hakios_say("pcie: wifi_irq: interrupt %u could not be attached (%d): the rings looked at as before\n", MSI_INTID, error);
		return false;
	}
	gic_v3_spi_route_boot(MSI_INTID);
	hakios_say("pcie: wifi_irq=1: the radio's MSIs (to %#x) are interrupt %u; found: address %#x_%08x enable %#x mask %#x, PARF's mask "
	    "%#x; a slow look every %u ms\n", address, MSI_INTID, msi.hi, msi.lo, msi.enable, msi.mask, msi.parf_mask, who->irq.slow_ms);
	return true;
}
