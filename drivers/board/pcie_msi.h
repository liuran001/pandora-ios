/*
 * The Wi-Fi's MSIs as an interrupt: the PCIe controller's own MSI receiver, in the place of the word of memory they have gone to.
 * pcie_msi.c; used by pk.c with wifi_irq=1.
 */
#ifndef HAKIOS_PCIE_MSI_H
#define HAKIOS_PCIE_MSI_H

#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>

#include "irq_wait.h"

#define HAKIOS_PCIE_MSIS        8u      /* the vectors listened for: an MSI's data is its vector's number, 0 to 7 */

struct hakios_pcie_msi {
	struct hakios_irq_source irq;                   /* .name: the driver's */
	volatile uint32_t rung[HAKIOS_PCIE_MSIS];       /* how often each vector was found rung */
	uint32_t rung_seen[HAKIOS_PCIE_MSIS], missed[HAKIOS_PCIE_MSIS];
};

/* pcie.c: the receiver takes what the radio writes to this address; false: refused, all as before. Thread context. */
bool hakios_pcie_radio_msi_listen(uint32_t address, struct hakios_pcie_msi *who);

bool hakios_pcie_msi_listen(vm_offset_t dbi, vm_offset_t parf, uint32_t address, struct hakios_pcie_msi *who);
void hakios_pcie_msi_rearm(void);       /* before each sleep: the interrupt masks itself until then */
void hakios_pcie_msi_leave(void);       /* as it was found; before the controller is reset or loses its clocks. May be called twice */
bool hakios_pcie_msi_listening(void);

/*
 * After a slow look: which vectors' work was there without an interrupt. A vector that has not rung for its own work three times
 * running sends the source back to looking, even while the others ring. True: there was work.
 */
bool hakios_pcie_msi_missed(struct hakios_pcie_msi *who, const bool work[HAKIOS_PCIE_MSIS]);

#endif /* HAKIOS_PCIE_MSI_H */
