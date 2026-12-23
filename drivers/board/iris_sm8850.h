/*
 * Between the video decoder's two files: iris_sm8850.c (the unit itself: power, clocks, memory, firmware, the core's life) and
 * iris_device.c (/dev/hakios-iris, the sessions). Everything here is called with iris_lock held unless it says otherwise.
 */
#ifndef HAKIOS_IRIS_SM8850_H
#define HAKIOS_IRIS_SM8850_H

#include <kern/locks.h>
#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>

#include "iris_core.h"

/* memory the unit reaches: the kernel's mapping of it (cached) and the unit's own address */
struct iris_dma {
	struct iris_dma *next;
	vm_offset_t va;
	uint32_t iova, bytes;
};

extern lck_mtx_t iris_lock;
extern struct qcom_iris_core iris_core;
extern unsigned iris_recoveries;
extern uint64_t iris_interrupts;

/* zeroed memory mapped for the unit, NULL when there is none (at most a second is waited for some) */
struct iris_dma *iris_dma_alloc(uint32_t bytes);
/* taken back; while the unit runs and is no longer trusted, only once it is off (a write to a page that is gone stops the bus) */
void iris_dma_free(struct iris_dma *dma);

/* the unit up and its firmware answering: 0 or an errno. ENXIO: given up for this run. The lock is let go meanwhile. */
int iris_unit_start(void);
/* ... and off, firmware unloaded, whatever state it was in; the sessions there were have failed */
void iris_unit_stop(void);
/* the unit no longer answers as it must: it is stopped soon, by iris_unit_work() */
void iris_unit_distrust(const char *why);
bool iris_unit_trusted(void);

/* what the unit has said is taken in; then a sleep of at most `ms' (10 at a time, less when it speaks), the lock let go, and again */
void iris_unit_wait(unsigned ms);
/* the timers: recovery, power collapse, the unit off when nobody has used it for ten seconds. From the driver's own thread. */
void iris_unit_work(bool in_use);
uint64_t iris_now_ms(void);             /* (no lock needed) */

/* iris_device.c: the node made (no lock); the sessions of processes that are gone closed; how many there are */
bool iris_device_make(void);
unsigned iris_device_work(void);

#endif /* HAKIOS_IRIS_SM8850_H */
