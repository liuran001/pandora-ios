/*
 * (2026-12-24, boot-arg usb=1, off by default; never run on a phone) The kernel's log over the USB cable, live.
 *
 * The controller behind the USB-C port (Synopsys DWC3 in the SM8850, usb@a600000) is brought up as a device with one function, a serial
 * port (CDC-ACM; Windows, macOS and Linux have its driver): what the log gets, the port sends.
 * High speed only: the USB 3 PHY, the repeater, the Type-C side, the charger and Vbus are never touched.
 *
 *   usb=1        as above
 *   usb=2        looks only: power, clocks, the controller and the SMMU's route for it as they were found; nothing is written
 *   usb_trace=N  the first N events of the controller after each bus reset into the log (0)
 *   kern.hakios.usb   how it stands, a line
 *
 * WHO CAN READ IT: any computer at the other end of the cable, without asking, for as long as usb=1 is there; the log has names of
 * networks and of apps in it. Nothing comes in: what the computer sends is counted and thrown away.
 *
 * WHEN IT IS THERE. The charger's side tells a computer from a wall plug by the same two wires (D+ and D-), and a fast charger is asked for its
 * voltage over them, so the pull-up by which a device shows itself is on only while the charger's processor has said for 3 s that the
 * other end is no such plug (usb_may_show()), so it needs soccp=N. It goes off again when that changes, and when nobody answers for 5 s (a PD
 * charger says nothing about whether it is a computer): three such times and the cable has to be plugged in anew.
 *
 * WHAT IS SENT WHEN. Nothing until a program opens the port (DTR, which terminals set); then the last 128 KB of the log and what follows.
 *
 * MEMORY. The controller reads and writes main memory (events, transfers), so nothing is started unless the SMMU lets its stream (0x40)
 * through untranslated, as the loader leaves it: any other route is said and left alone.
 *
 * Origin: UniXNU-iceland (mzakamin-hub/UniXNU-iceland, drivers/xnu/bsd/dev/hakios_iceland_usbcon.c; Copyright (c) 2026, UniXNU-iceland
 * contributors, BSD-2-Clause-Patent), whose device half this is, cut down: run there on an SM8850 tablet. It follows UniXNU-piano's PianoDwc3
 * (same licence) and takes register facts from mainline Linux (dwc3, phy-qcom-m31-eusb2, gcc-kaanapali, tcsrcc-kaanapali). This phone's own
 * device tree has the same controller, PHY (88e3000, qcom,usb-m31-eusb2-phy), stream and clocks. Left out: the host role, the debugger, commands
 * and a keyboard from the computer, DisplayPort. New: usb_may_show() and going away again, the route as a condition, the sysctl.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/atomic.h>
#include <vm/vm_kern_xnu.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#define HAKIOS_MMIO_EXACT               /* (the SMMU's page is the hypervisor's imitation) */
#include "mmio.h"
#include "log.h"
#include "charge_policy.h"              /* what the charger's processor calls the other end: CHARGER_* */

extern bool hakios_usb_source(uint32_t *type, uint32_t *reading);      /* soccp_battery.c: is there power on the port, and from what */
extern void loader_log_tap_install(void (*tap)(char c), uint32_t before);      /* arch/arm64/kernel/loader_return.c */

void hakios_usb_console_init(void);
void hakios_usb_quiesce(void);

/* ---- hardware facts (the sources above) -------------------------------------------------------------------- */
#define GCC_USB_PA      0x00139000ULL           /* GCC 0x100000 + 0x39000: the USB30_PRIM block */
#define G_BCR           0x000                   /* GCC_USB30_PRIM_BCR */
#define G_GDSCR         0x004                   /* usb30_prim_gdsc: bit 0 SW_COLLAPSE, bit 31 PWR_ON */
#define G_CFG_GDSCR     0x008                   /* bit 16 POWER_UP_COMPLETE (POLL_CFG_GDSCR) */
#define G_MASTER        0x018                   /* branch CBCRs: bit 0 enable, bit 1 HW_CTL, bit 31 CLK_OFF */
#define G_SLEEP         0x028
#define G_UTMI          0x02c
#define G_MASTER_RCG    0x034
#define G_UTMI_RCG      0x04c
#define G_CFG_NOC       0x090                   /* voted, hardware clock gating */
#define G_AGGRE         0x094                   /* voted, hardware clock gating */
#define GCC_QUSB2_PA    0x00112000ULL           /* GCC_QUSB2PHY_PRIM_BCR, the M31 PHY's reset */
#define TCSR_PA         0x01fd5000ULL           /* TCSR 0x1fc0000 + 0x15000 */
#define T_USB2_CLKREF   0x05c                   /* tcsr_usb2_clkref_en 0x1505c, bit 0 */
#define M31_PA          0x088e3000ULL
#define DWC_PA          0x0a60c000ULL           /* the core's global and device registers, 0xc000-0xcfff */
#define QS_PA           0x0a6f8000ULL           /* QSCRATCH at 0xf8800 */
#define SMMU_PA         0x15000000ULL
#define USB_STREAM      0x40u

/* DWC3 (core offsets) */
#define GCTL            0xc110
#define GSNPSID         0xc120
#define GHWPARAMS0      0xc140
#define GHWPARAMS1      0xc144
#define GHWPARAMS3      0xc14c
#define GHWPARAMS7      0xc15c
#define GUSB2PHYCFG     0xc200
#define GUSB3PIPECTL    0xc2c0
#define GEVNTADRLO      0xc400
#define GEVNTADRHI      0xc404
#define GEVNTSIZ        0xc408
#define GEVNTCOUNT      0xc40c
#define DCFG            0xc700
#define DCTL            0xc704
#define DEVTEN          0xc708
#define DSTS            0xc70c
#define DALEPENA        0xc720
#define DEPCMD(n)       (0xc80cu + 16u * (n))   /* PAR2, PAR1, PAR0 at -12, -8, -4 */

#define RUN_STOP        (1u << 31)
#define CSFTRST         (1u << 30)
#define DEVCTRLHLT      (1u << 22)
#define CMDACT          (1u << 10)
#define FORCERM         (1u << 11)
#define TRB_HWO         (1u << 0)
#define TRB_LST         (1u << 1)
#define TRB_CHN         (1u << 2)
#define TRB_ISP_IMI     (1u << 10)
#define TRB_IOC         (1u << 11)
enum { C_EPCFG = 1, C_XFERRES = 2, C_SETSTALL = 4, C_CLRSTALL = 5, C_START = 6, C_END = 8, C_STARTCFG = 9 };
enum { T_NORMAL = 1, T_SETUP = 2, T_STATUS2 = 3, T_STATUS3 = 4, T_DATA = 5 };
enum { E_CONTROL = 0, E_BULK = 2, E_INTR = 3 };

/* QSCRATCH (in its page) */
#define QS_GENERAL      0x808                   /* bit 0 PIPE_UTMI_CLK_SEL, 3 PIPE3_PHYSTATUS_SW, 8 PIPE_UTMI_CLK_DIS */
#define QS_HS_PHY       0x810                   /* bit 20 UTMI_OTG_VBUS_VALID, 28 SW_SESSVLD_SEL */
#define QS_SS_PHY       0x830                   /* bit 24 LANE0_PWR_PRESENT */
/* the M31 PHY's init (offset, mask, value in place): setup, FSEL 38.4 MHz, override, reset (Linux m31 :85-116, 220-225) */
static const uint32_t m31_seq[][3] = {
	{ 0x094, 0x02, 0x02 }, { 0x050, 0x02, 0x02 }, { 0x054, 0x01, 0x01 }, { 0x154, 0x01, 0x00 }, { 0x0b8, 0x01, 0x01 },
	{ 0x054, 0x70, 0x60 },
	{ 0x1a8, 0x80, 0x80 }, { 0x16c, 0x0c, 0x00 }, { 0x17c, 0x0f, 0x07 }, { 0x168, 0x07, 0x00 }, { 0x15c, 0x03, 0x00 },
	{ 0x064, 0x08, 0x08 }, { 0x064, 0x04, 0x04 }, { 0x03c, 0x01, 0x01 }, { 0x054, 0x02, 0x02 }, { 0x054, 0x04, 0x00 },
	{ 0x050, 0x02, 0x00 }, { 0x064, 0x08, 0x00 }, { 0x094, 0x02, 0x00 },
};

/* ---- the DMA region: physically contiguous, the kernel's cacheable view, clean+invalidate at every hand-over ---- */
#define DMA_BYTES       0x8000u
#define EV_OFF          0x0000u                 /* event buffer 0, 4 KiB */
#define EV_BYTES        0x1000u
#define TRB_OFF(p)      (0x1000u + 128u * (p))  /* two TRBs per physical endpoint, 128 bytes apart (cache lines) */
#define SETUP_OFF       0x1800u
#define ZERO_OFF        0x1880u
#define EP0_OFF         0x2000u
#define EP0_BYTES       0x1000u
#define OUT_OFF         0x3000u
#define OUT_BYTES       0x1000u
#define IN_OFF          0x4000u
#define IN_BYTES        0x4000u
#define NPHYS           6u                      /* EP0 out/in; 1 IN notify (3); 2 OUT (4), 2 IN (5) */
#define P_NOTIFY        3u
#define P_OUT           4u
#define P_IN            5u
#define RING_BYTES      (256u * 1024u)
#define RING_BEFORE     (128u * 1024u)          /* what the log had before the tap: its last part */

#ifndef MS
#define MS(n)           (n)                     /* (the test shortens the long waits) */
#endif

enum { S_OFF, S_UP, S_WAIT, S_RUN, S_STOP, S_FAIL };

static struct {
	uint32_t level, trace, state;
	bool powered;                           /* the core's GDSC and clocks read on: its registers may be touched */
	bool quiet;                             /* in loader_return(): busy waits only */
	bool shown;                             /* RUN_STOP: the computer sees a device */
	bool from_start;                        /* the port was opened: the log's last part first */
	vm_offset_t gcc, qusb, tcsr, m31, dwc, qs;
	uint8_t *dma;
	uint64_t dma_pa;
	uint32_t line;                          /* the data cache line (CTR_EL0.DminLine) */
	uint32_t ev_pos;
	uint32_t snpsid;
	/* gadget */
	uint8_t phase, data_phys, status_phys, three_stage, configured, address, high_speed, pend_addr, pend_cfg;
	uint8_t new_addr, new_cfg, out_line_coding;
	uint16_t mps;
	struct { uint8_t busy, res; uint32_t posted; } ep[NPHYS];
	uint8_t line_coding[7];
	uint16_t line_state;
	uint32_t trace_left;
	uint64_t ep0_since;
	uint64_t heard;                         /* when the bus was last seen awake */
	/* counters */
	uint32_t events, resets, connects, disconnects, setups, stalls, cmd_errors, stale, shows;
	uint64_t in_bytes, out_bytes;
} u;

static char *ring;
static uint32_t ring_head, ring_tail;   /* producer: the tap, under the loader log's lock; consumer: one at a time */
static uint64_t ring_drops, drops_told;
static uint32_t in_op;                  /* the USB thread is inside the gadget: a quiesce then only halts */

enum { PH_IDLE, PH_SETUP, PH_DATA, PH_WAIT_STATUS, PH_STATUS };

/* ---- the log's tap and its ring ----------------------------------------------------------------------------- */
static void
usb_tap(char c)
{
	uint32_t h = ring_head;

	if (h - os_atomic_load(&ring_tail, acquire) >= RING_BYTES) {
		ring_drops++;
		return;
	}
	ring[h & (RING_BYTES - 1)] = c;
	os_atomic_store(&ring_head, h + 1, release);
}

static uint32_t
ring_take(uint8_t *dst, uint32_t cap)
{
	uint32_t t = ring_tail, n = os_atomic_load(&ring_head, acquire) - t;

	if (n > cap) {
		n = cap;
	}
	for (uint32_t i = 0; i < n; i++) {
		dst[i] = (uint8_t)ring[(t + i) & (RING_BYTES - 1)];
	}
	os_atomic_store(&ring_tail, t + n, release);
	return n;
}

static uint32_t
ring_used(void)
{
	return os_atomic_load(&ring_head, acquire) - ring_tail;
}

/* ---- time, cache, registers ----------------------------------------------------------------------------------- */
static inline void
barrier(void)
{
#if defined(__arm64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

#define GCC(o)  (u.gcc + (o))
#define DWC(o)  (u.dwc + ((o) - 0xc000u))
#define QS(o)   (u.qs + (o))
#define M31(o)  (u.m31 + (o))

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* the USB thread may sleep (delay() blocks there); inside loader_return() (quiet) only a busy wait on the timebase */
static void
wait_us(uint32_t us)
{
	uint64_t interval, deadline;

	if (!u.quiet) {
		delay(us);
		return;
	}
	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &interval);
	deadline = mach_absolute_time() + interval;
	while (mach_absolute_time() < deadline) {
#if defined(__arm64__)
		__asm__ volatile ("yield" : : : "memory");
#endif
	}
}

/* until (reg & mask) == want; false at the limit */
static bool
wait_bits(vm_offset_t reg, uint32_t mask, uint32_t want, uint32_t limit_us, uint32_t step_us)
{
	for (uint32_t t = 0; t <= limit_us; t += step_us) {
		if ((rd(reg) & mask) == want) {
			return true;
		}
		wait_us(step_us);
	}
	return (rd(reg) & mask) == want;
}

static void
set_bits(vm_offset_t r, uint32_t clear, uint32_t set)
{
	wr(r, (rd(r) & ~clear) | set);
	barrier();
}

/* clean and invalidate [off, off + len) of the DMA region to the point of coherency */
static void
dma_sync(uint32_t off, uint32_t len)
{
	uintptr_t a = ((uintptr_t)u.dma + off) & ~((uintptr_t)u.line - 1), end = (uintptr_t)u.dma + off + len;

	for (; a < end; a += u.line) {
#if defined(__arm64__)
		__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
#endif
	}
	barrier();
}

/* ---- as it was found (read only) ------------------------------------------------------------------------------- */
/* the core's registers may be read: GDSC on, the block not held in reset, the master and AXI branches running */
static bool
clocks_on(void)
{
	return (rd(GCC(G_GDSCR)) & (1u << 31)) && !(rd(GCC(G_BCR)) & 1u) && !(rd(GCC(G_MASTER)) & (1u << 31)) &&
	       (!(rd(GCC(G_CFG_NOC)) & (1u << 31)) || (rd(GCC(G_CFG_NOC)) & 2u)) &&
	       (!(rd(GCC(G_AGGRE)) & (1u << 31)) || (rd(GCC(G_AGGRE)) & 2u));
}

static void
census(const char *when)
{
	hakios_say("usb: %s: gdscr %08x cfg %08x bcr %08x master %08x sleep %08x utmi %08x cfg_noc %08x aggre %08x "
	    "rcg %08x/%08x %08x/%08x qusb2 bcr %08x clkref %08x\n", when, rd(GCC(G_GDSCR)), rd(GCC(G_CFG_GDSCR)),
	    rd(GCC(G_BCR)), rd(GCC(G_MASTER)), rd(GCC(G_SLEEP)), rd(GCC(G_UTMI)), rd(GCC(G_CFG_NOC)), rd(GCC(G_AGGRE)),
	    rd(GCC(G_MASTER_RCG)), rd(GCC(G_MASTER_RCG + 4)), rd(GCC(G_UTMI_RCG)), rd(GCC(G_UTMI_RCG + 4)), rd(u.qusb),
	    rd(u.tcsr + T_USB2_CLKREF));
	u.powered = clocks_on();
	if (!u.powered) {
		hakios_say("usb: %s: the core is off, in reset or unclocked: its registers are not read\n", when);
		return;
	}
	hakios_say("usb: %s: core %08x gctl %08x dcfg %08x dctl %08x dsts %08x u2phy %08x u3pipe %08x ev %08x%08x/%08x/%08x "
	    "hw0 %08x hw1 %08x hw3 %08x hw7 %08x qs %08x %08x %08x\n", when, rd(DWC(GSNPSID)), rd(DWC(GCTL)), rd(DWC(DCFG)),
	    rd(DWC(DCTL)), rd(DWC(DSTS)), rd(DWC(GUSB2PHYCFG)), rd(DWC(GUSB3PIPECTL)), rd(DWC(GEVNTADRHI)),
	    rd(DWC(GEVNTADRLO)), rd(DWC(GEVNTSIZ)), rd(DWC(GEVNTCOUNT)), rd(DWC(GHWPARAMS0)), rd(DWC(GHWPARAMS1)),
	    rd(DWC(GHWPARAMS3)), rd(DWC(GHWPARAMS7)), rd(QS(QS_GENERAL)), rd(QS(QS_HS_PHY)), rd(QS(QS_SS_PHY)));
}

/* stream 0x40's route, read only: global page 0 and the bank's own page. true: what the controller asks for reaches memory as it is */
static bool
route_is_plain(void)
{
	vm_offset_t g = ml_io_map(SMMU_PA, 0x1000), cb;
	uint32_t id0, id1, n, cr0, smr, s2cr = 0, slot = ~0u, pages, shift, sctlr;
	bool plain;

	if (g == 0) {
		return false;
	}
	id0 = rd(g + 0x20);
	id1 = rd(g + 0x24);
	cr0 = rd(g);
	n = id0 & 0xff;
	for (uint32_t i = 0; i < n && i < 128; i++) {
		smr = rd(g + 0x800 + 4 * i);
		if ((smr & 0x80000000u) && ((smr ^ USB_STREAM) & 0x7fffu & ~((smr >> 16) & 0x7fffu)) == 0) {
			slot = i;
			s2cr = rd(g + 0xc00 + 4 * i);
			break;
		}
	}
	if (slot == ~0u) {
		/* no entry: through, unless the SMMU is on (CLIENTPD 0) and faults what it does not know (USFCFG) */
		plain = (cr0 & 1) != 0 || (cr0 & 1u << 10) == 0;
		hakios_say("usb: smmu: id0 %08x cr0 %08x: no entry for stream 0x40: %s\n", id0, cr0, plain ? "through" : "REFUSED");
		return plain;
	}
	if (((s2cr >> 16) & 3) != 0) {          /* 1 bypass, 2 fault */
		plain = ((s2cr >> 16) & 3) == 1;
		hakios_say("usb: smmu: cr0 %08x: stream 0x40: slot %u, s2cr %08x: %s\n", cr0, slot, s2cr, plain ? "through" : "REFUSED");
		return plain;
	}
	shift = (id1 >> 31) ? 16 : 12;
	pages = 2u << ((id1 >> 28) & 7);
	cb = ml_io_map(SMMU_PA + ((uint64_t)(pages + (s2cr & 0xff)) << shift), 0x1000);
	if (cb == 0) {
		return false;
	}
	sctlr = rd(cb);
	plain = (sctlr & 1) == 0;               /* M: this bank translates */
	hakios_say("usb: smmu: cr0 %08x: stream 0x40: slot %u, bank %u, sctlr %08x: %s\n", cr0, slot, s2cr & 0xff, sctlr,
	    plain ? "through" : "TRANSLATED by tables that are not ours");
	return plain;
}

/* ---- endpoint commands and transfers ------------------------------------------------------------------------- */
static bool
cmd(uint32_t phys, uint32_t command, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *result)
{
	vm_offset_t c = DWC(DEPCMD(phys));
	uint32_t v = 0;

	wr(c - 12, p2);
	wr(c - 8, p1);
	wr(c - 4, p0);
	barrier();
	wr(c, command | CMDACT);
	if ((command & 0xf) == C_END) {
		/* END TRANSFER without CmdIOC: no CmdAct poll (DWC_usb31 need not clear it), 2 ms instead (gadget.c:385-392, 446-448) */
		wait_us(2000);
		return true;
	}
	for (uint32_t i = 0; i < 1000; i++) {
		v = rd(c);
		if (!(v & CMDACT)) {
			if (result != NULL) {
				*result = v;
			}
			if ((v >> 12) & 0xf) {
				u.cmd_errors++;
				hakios_say("usb: ep %u command %#x: status %u\n", phys, command & 0xf, (v >> 12) & 0xf);
				return false;
			}
			return true;
		}
		wait_us(10);
	}
	u.cmd_errors++;
	hakios_say("usb: ep %u command %#x: timeout (%08x)\n", phys, command & 0xf, v);
	return false;
}

static bool
ep_config(uint32_t phys, uint32_t type, uint32_t mps, bool modify, uint32_t interval_m1)
{
	uint32_t p0 = (type << 1) | (mps << 3) | (modify ? 2u << 30 : 0), p1 = (1u << 8) | (phys << 25);

	if ((phys & 1) && type != E_CONTROL) {
		p0 |= (phys >> 1) << 17;                /* IN endpoint n sends from TX FIFO n */
	}
	if (type == E_CONTROL) {
		p1 |= 1u << 10;                         /* XferNotReady: the control stages */
	}
	if (type == E_INTR) {
		p1 |= interval_m1 << 16;
	}
	return cmd(phys, C_EPCFG, p0, p1, 0, NULL);
}

static bool
xfer_start(uint32_t phys, uint32_t off, uint32_t len, uint32_t ctl, bool zlp)
{
	volatile uint32_t *t = (volatile uint32_t *)(void *)(u.dma + TRB_OFF(phys));
	uint64_t buf = u.dma_pa + off, zero = u.dma_pa + ZERO_OFF, trb = u.dma_pa + TRB_OFF(phys);
	uint32_t v = 0;

	t[0] = (uint32_t)buf;
	t[1] = (uint32_t)(buf >> 32);
	t[2] = len;
	if (zlp) {
		t[4] = (uint32_t)zero;
		t[5] = (uint32_t)(zero >> 32);
		t[6] = 0;
		t[7] = TRB_HWO | TRB_LST | TRB_IOC | TRB_ISP_IMI | (ctl << 4);
		t[3] = TRB_HWO | TRB_CHN | (ctl << 4);
	} else {
		t[3] = TRB_HWO | TRB_LST | TRB_IOC | TRB_ISP_IMI | (ctl << 4);
	}
	if (len != 0) {
		dma_sync(off, len);
	}
	dma_sync(TRB_OFF(phys), 32);
	u.ep[phys].busy = 1;                    /* even a refused START may have read the TRB: ours again only by END */
	u.ep[phys].posted = len;
	if (!cmd(phys, C_START, (uint32_t)(trb >> 32), (uint32_t)trb, 0, &v)) {
		cmd(phys, C_END | FORCERM, 0, 0, 0, NULL);
		u.ep[phys].busy = 0;
		return false;
	}
	u.ep[phys].res = (uint8_t)((v >> 16) & 0x7f);
	return true;
}

static void
xfer_end(uint32_t phys)
{
	if (!u.ep[phys].busy) {
		return;
	}
	/* ForceRM, no completion event: the TRB is ours again after cmd()'s wait (PianoDwc3 endXfer; gadget.c:1796-1829) */
	cmd(phys, C_END | FORCERM | ((uint32_t)u.ep[phys].res << 16), 0, 0, 0, NULL);
	u.ep[phys].busy = 0;
}

static void
arm_setup(void)
{
	u.phase = PH_SETUP;
	u.ep0_since = now_us();
	if (!xfer_start(0, SETUP_OFF, 8, T_SETUP, false)) {
		hakios_say("usb: SETUP not armed\n");
	}
}

static void
stall_restart(void)
{
	u.stalls++;
	xfer_end(0);
	xfer_end(1);
	cmd(0, C_SETSTALL, 0, 0, 0, NULL);      /* cleared by the core with the next SETUP */
	u.pend_addr = u.pend_cfg = 0;
	arm_setup();
}

/*
 * ---- descriptors (USB 2.0 ch. 9, the IAD ECN, CDC 1.2 / PSTN 1.2): one ACM function behind an interface association,
 * as PianoDwc3's (a composite device: Windows' usbccgp + usbser, Linux cdc_acm and macOS bind it with no driver) ----
 */
static uint8_t d_device[18] = { 18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1 };
static uint8_t d_config[75] = {
	9, 2, 75, 0, 2, 1, 0, 0xc0, 50,                         /* type patched (2 or 7), self powered */
	8, 0x0b, 0, 2, 0x02, 0x02, 0x01, 0,                     /* interface association: interfaces 0-1, CDC ACM */
	9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,                     /* communications interface, ACM, AT commands */
	5, 0x24, 0x00, 0x10, 0x01,                              /* header, CDC 1.10 */
	5, 0x24, 0x01, 0x00, 1,                                 /* call management: data interface 1 */
	4, 0x24, 0x02, 0x02,                                    /* ACM: line coding and serial state */
	5, 0x24, 0x06, 0, 1,                                    /* union */
	7, 5, 0x81, 0x03, 16, 0, 9,                             /* notification IN: interval patched */
	9, 4, 1, 0, 2, 0x0a, 0, 0, 0,                           /* data interface */
	7, 5, 0x02, 0x02, 0, 2, 0,                              /* bulk OUT: packet size patched */
	7, 5, 0x82, 0x02, 0, 2, 0,                              /* bulk IN */
};
static char s_maker[] = "pandora";
static char s_product[] = "pandora kernel log";
static char s_serial[] = "PANDORA-LOG";
static uint32_t
config_descriptor(uint8_t *out, uint8_t type, bool hs)
{
	memcpy(out, d_config, sizeof(d_config));
	out[1] = type;
	out[51] = hs ? 9 : 32;                          /* the notification endpoint's interval: 32 ms either way */
	out[65] = out[72] = hs ? 0x00 : 0x40;           /* the bulk pair's packet size: 512 or 64 */
	out[66] = out[73] = hs ? 0x02 : 0x00;
	return sizeof(d_config);
}

static uint32_t
string_descriptor(uint8_t *out, uint32_t index)
{
	const char *s = index == 1 ? s_maker : index == 2 ? s_product : s_serial;
	uint32_t n = 0;

	if (index == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;
		return 4;
	}
	if (index > 3) {
		return 0;
	}
	for (; s[n] != 0; n++) {
		out[2 + 2 * n] = (uint8_t)s[n];
		out[3 + 2 * n] = 0;
	}
	out[0] = (uint8_t)(2 + 2 * n);
	out[1] = 3;
	return 2 + 2 * n;
}

/* ---- the bulk side ------------------------------------------------------------------------------------------- */
static void
unconfigure(void)
{
	for (uint32_t p = 2; p < NPHYS; p++) {
		xfer_end(p);
	}
	wr(DWC(DALEPENA), 3);
	u.configured = 0;
}

static bool
configure(void)
{
	uint32_t mps = u.high_speed ? 512 : 64;

	if (!ep_config(P_NOTIFY, E_INTR, 16, false, u.high_speed ? 8 : 0) || !ep_config(P_OUT, E_BULK, mps, false, 0) ||
	    !ep_config(P_IN, E_BULK, mps, false, 0)) {
		return false;
	}
	wr(DWC(DALEPENA), 3u | 1u << P_NOTIFY | 1u << P_OUT | 1u << P_IN);
	return true;
}

static uint32_t
pump(void)
{
	uint8_t *in = u.dma + IN_OFF;
	uint32_t n = 0, mps = u.high_speed ? 512 : 64;
	uint64_t drops;

	if (!u.configured) {
		return 0;
	}
	if (!u.ep[P_OUT].busy) {
		xfer_start(P_OUT, OUT_OFF, OUT_BYTES, T_NORMAL, false);
	}
	if (u.ep[P_IN].busy || !(u.line_state & 1)) {
		return 0;
	}
	if (u.from_start && !u.quiet) {
		/* (without the tap nobody writes the ring; with it back, what the log ends with is in it before anything new) */
		u.from_start = false;
		loader_log_tap_install(NULL, 0);
		ring_tail = ring_head;
		loader_log_tap_install(usb_tap, RING_BEFORE);
	}
	drops = ring_drops;
	if (drops != drops_told) {
		n = (uint32_t)snprintf((char *)in, 64, "\n[usb: %llu bytes dropped]\n", drops - drops_told);
		drops_told = drops;
	}
	n += ring_take(in + n, IN_BYTES - n);
	if (n != 0) {
		/* a transfer that ends on a packet boundary gets a zero-length packet: the host's read completes now */
		xfer_start(P_IN, IN_OFF, n, T_NORMAL, n % mps == 0);
	}
	return n;
}

static void
bulk_complete(uint32_t phys)
{
	volatile uint32_t *t = (volatile uint32_t *)(void *)(u.dma + TRB_OFF(phys));
	uint32_t got;

	dma_sync(TRB_OFF(phys), 32);
	if (!u.ep[phys].busy || (t[3] & TRB_HWO)) {
		u.stale++;
		return;
	}
	u.ep[phys].busy = 0;
	if (phys == P_IN) {
		u.in_bytes += u.ep[phys].posted;
	} else if (phys == P_OUT) {
		got = (t[2] & 0xffffff) <= u.ep[phys].posted ? u.ep[phys].posted - (t[2] & 0xffffff) : 0;
		u.out_bytes += got;             /* (never looked at) */
	}
}

/* ---- EP0 (the SETUP / DATA / STATUS stages) ------------------------------------------------------------------- */
enum { R_STALL, R_NONE, R_IN, R_OUT };

static uint32_t
dispatch(const uint8_t *s, uint32_t *len)
{
	uint8_t type = s[0], req = s[1], *d = u.dma + EP0_OFF;
	uint16_t value = (uint16_t)(s[2] | s[3] << 8), index = (uint16_t)(s[4] | s[5] << 8), length = (uint16_t)(s[6] | s[7] << 8);
	bool in = (type & 0x80) != 0;

	*len = 0;
	if ((type & 0x60) == 0x00) {
		switch (req) {
		case 0x00:                              /* GET_STATUS */
			if (!in || length < 2) {
				return R_STALL;
			}
			d[0] = (type & 0x1f) == 0 ? 1 : 0;      /* self powered */
			d[1] = 0;
			*len = 2;
			return R_IN;
		case 0x01:                              /* CLEAR_FEATURE */
		case 0x03:                              /* SET_FEATURE */
			if (in || length) {
				return R_STALL;
			}
			if ((type & 0x1f) == 2 && value == 0) {         /* ENDPOINT_HALT on one of ours */
				uint32_t phys = ((index & 0xf) << 1) | ((index >> 7) & 1);

				if (phys < 2 || phys >= NPHYS || phys == 2 || !u.configured) {
					return phys < 2 ? R_NONE : R_STALL;
				}
				if (req == 0x01) {
					xfer_end(phys);
				}
				cmd(phys, req == 0x01 ? C_CLRSTALL : C_SETSTALL, 0, 0, 0, NULL);
				return R_NONE;
			}
			return (type & 0x1f) == 0 && value == 1 ? R_NONE : R_STALL;
		case 0x05:                              /* SET_ADDRESS: DCFG now, before the status stage (Linux ep0.c:607-626) */
			if (in || length || value > 127) {
				return R_STALL;
			}
			wr(DWC(DCFG), (rd(DWC(DCFG)) & ~(0x7fu << 3)) | ((uint32_t)value << 3));
			u.pend_addr = 1;
			u.new_addr = (uint8_t)value;
			return R_NONE;
		case 0x06:                              /* GET_DESCRIPTOR */
			if (!in) {
				return R_STALL;
			}
			switch (value >> 8) {
			case 1:
				memcpy(d, d_device, sizeof(d_device));
				*len = sizeof(d_device);
				break;
			case 2:
				*len = config_descriptor(d, 2, u.high_speed);
				break;
			case 3:
				*len = string_descriptor(d, value & 0xff);
				break;
			case 6:                         /* device qualifier */
				memcpy(d, d_device, 10);
				d[0] = 10; d[1] = 6; d[8] = 1; d[9] = 0;
				*len = 10;
				break;
			case 7:                         /* other speed configuration */
				*len = config_descriptor(d, 7, !u.high_speed);
				break;
			default:
				break;
			}
			return *len != 0 ? R_IN : R_STALL;
		case 0x08:                              /* GET_CONFIGURATION */
			if (!in || length < 1) {
				return R_STALL;
			}
			d[0] = u.configured;
			*len = 1;
			return R_IN;
		case 0x09:                              /* SET_CONFIGURATION: endpoints now, transfers after the status stage */
			if (in || length || value > 1 || u.address == 0) {
				return R_STALL;
			}
			unconfigure();
			if (value == 1 && !configure()) {
				return R_STALL;
			}
			u.pend_cfg = 1;
			u.new_cfg = (uint8_t)value;
			return R_NONE;
		case 0x0a:                              /* GET_INTERFACE */
			if (!in || length < 1 || index > 1 || !u.configured) {
				return R_STALL;
			}
			d[0] = 0;
			*len = 1;
			return R_IN;
		case 0x0b:                              /* SET_INTERFACE: alternate 0 only */
			return in || length || index > 1 || value != 0 || !u.configured ? R_STALL : R_NONE;
		default:
			return R_STALL;
		}
	}
	if ((type & 0x7f) == 0x21 && index == 0) {      /* CDC-ACM (PSTN) requests to the communications interface */
		switch (req) {
		case 0x20:                              /* SET_LINE_CODING */
			if (in || length < 7 || length > 64) {
				return R_STALL;
			}
			u.out_line_coding = 1;
			*len = length;
			return R_OUT;
		case 0x21:                              /* GET_LINE_CODING */
			if (!in || length == 0) {
				return R_STALL;
			}
			memcpy(d, u.line_coding, 7);
			*len = 7;
			return R_IN;
		case 0x22:                              /* SET_CONTROL_LINE_STATE (bit 0 DTR) */
		case 0x23:                              /* SEND_BREAK */
			if (in || length) {
				return R_STALL;
			}
			if (req == 0x22) {
				u.from_start |= (value & 1) && !(u.line_state & 1);
				u.line_state = value;
			}
			return R_NONE;
		default:
			return R_STALL;
		}
	}
	return R_STALL;
}

static void
setup_stage(void)
{
	uint8_t s[8];
	uint32_t n, kind, length;

	dma_sync(SETUP_OFF, 8);
	for (uint32_t i = 0; i < 8; i++) {
		s[i] = u.dma[SETUP_OFF + i];
	}
	u.setups++;
	u.heard = now_us();
	length = (uint32_t)(s[6] | s[7] << 8);
	u.pend_addr = u.pend_cfg = u.out_line_coding = 0;
	kind = dispatch(s, &n);
	if (u.trace_left != 0) {
		hakios_say("usb: setup %02x %02x %04x %04x %u -> %s %u\n", s[0], s[1], s[2] | s[3] << 8, s[4] | s[5] << 8, length,
		    kind == R_STALL ? "stall" : kind == R_NONE ? "status" : kind == R_IN ? "in" : "out", n);
	}
	switch (kind) {
	case R_STALL:
		stall_restart();
		return;
	case R_NONE:
		u.three_stage = 0;
		u.status_phys = 1;
		u.phase = PH_WAIT_STATUS;
		return;
	case R_IN:
		if (n > length) {
			n = length;
		}
		u.three_stage = 1;
		u.data_phys = 1;
		u.status_phys = 0;
		u.phase = PH_DATA;
		/* an IN reply shorter than wLength that ends on a packet boundary needs a zero-length packet */
		if (!xfer_start(1, EP0_OFF, n, T_DATA, n < length && n != 0 && n % u.mps == 0)) {
			stall_restart();
		}
		return;
	default:
		u.three_stage = 1;
		u.data_phys = 0;
		u.status_phys = 1;
		u.phase = PH_DATA;
		if (!xfer_start(0, EP0_OFF, (n + u.mps - 1) / u.mps * u.mps, T_DATA, false)) {
			stall_restart();
		}
		return;
	}
}

static void
status_done(void)
{
	if (u.pend_addr) {
		u.address = u.new_addr;
	}
	if (u.pend_cfg) {
		u.configured = u.new_cfg;
		if (u.configured) {
			hakios_say("usb: configured (%s speed): the log goes out\n", u.high_speed ? "high" : "full");
		}
	}
	u.pend_addr = u.pend_cfg = 0;
}

static void
ep0_event(uint32_t phys, uint32_t type, uint32_t status)
{
	volatile uint32_t *t = (volatile uint32_t *)(void *)(u.dma + TRB_OFF(phys));

	if (type == 1) {                                /* XferComplete */
		dma_sync(TRB_OFF(phys), 32);
		if (!u.ep[phys].busy || (t[3] & TRB_HWO)) {
			u.stale++;
			return;
		}
		u.ep[phys].busy = 0;
		u.ep0_since = now_us();
		switch (u.phase) {
		case PH_SETUP:
			if (phys == 0) {
				setup_stage();
			}
			return;
		case PH_DATA:
			if ((t[2] >> 28) == 2) {        /* SETUP pending: the host gave up on this request */
				arm_setup();
				return;
			}
			if (phys != u.data_phys) {
				u.stale++;
				return;
			}
			if (phys == 0 && u.out_line_coding) {
				dma_sync(EP0_OFF, 64);
				memcpy(u.line_coding, u.dma + EP0_OFF, 7);
			}
			u.phase = PH_WAIT_STATUS;
			return;
		case PH_STATUS:
			if (phys == u.status_phys) {
				status_done();
				arm_setup();
			}
			return;
		default:
			u.stale++;
			return;
		}
	}
	if (type != 3) {                                /* XferNotReady: status 1 data stage, 2 status stage */
		return;
	}
	if ((status & 3) == 1 && u.phase == PH_DATA && phys != u.data_phys) {
		stall_restart();
		return;
	}
	if ((status & 3) == 2 && (u.phase == PH_WAIT_STATUS || u.phase == PH_DATA)) {
		u.ep0_since = now_us();
		if (phys != u.status_phys) {
			stall_restart();
			return;
		}
		if (u.phase == PH_DATA) {
			xfer_end(u.data_phys);          /* a short data stage: the host moved on */
		}
		u.phase = PH_STATUS;
		if (!xfer_start(phys, ZERO_OFF, 0, u.three_stage ? T_STATUS3 : T_STATUS2, false)) {
			stall_restart();
		}
	}
}

static void
bus_reset(bool rearm)
{
	unconfigure();
	xfer_end(0);
	xfer_end(1);
	wr(DWC(DCFG), rd(DWC(DCFG)) & ~(0x7fu << 3));
	u.address = 0;
	u.pend_addr = u.pend_cfg = 0;
	u.line_state = 0;
	u.phase = PH_IDLE;
	if (u.resets + u.disconnects <= 8) {
		u.trace_left = u.trace;
	}
	if (rearm) {
		arm_setup();
	}
}

static void
handle(uint32_t e)
{
	uint32_t phys, type;

	u.events++;
	if (u.trace_left != 0) {
		u.trace_left--;
		hakios_say("usb: ev %08x phase %u busy %u/%u dsts %08x\n", e, u.phase, u.ep[0].busy, u.ep[1].busy, rd(DWC(DSTS)));
	}
	if (e & 1) {
		if ((e >> 1) & 0x7f) {
			return;
		}
		switch ((e >> 8) & 0xf) {
		case 0:                                 /* disconnect */
			u.disconnects++;
			bus_reset(false);
			break;
		case 1:                                 /* USB reset */
			u.resets++;
			bus_reset(true);
			break;
		case 2:                                 /* connect done */
			u.connects++;
			u.high_speed = (rd(DWC(DSTS)) & 7) == 0;
			u.mps = 64;
			ep_config(0, E_CONTROL, 64, true, 0);
			ep_config(1, E_CONTROL, 64, true, 0);
			if (!u.ep[0].busy && !u.ep[1].busy) {
				arm_setup();
			}
			break;
		case 9:                                 /* erratic error */
		case 11:                                /* event buffer overflow */
			hakios_say("usb: device event %u (dsts %08x)\n", (e >> 8) & 0xf, rd(DWC(DSTS)));
			break;
		default:
			break;
		}
		return;
	}
	phys = (e >> 1) & 0x1f;
	type = (e >> 6) & 0xf;
	if (phys < 2) {
		ep0_event(phys, type, (e >> 12) & 0xf);
	} else if (phys < NPHYS && type == 1) {
		bulk_complete(phys);
	}
}

static uint32_t
poll_events(void)
{
	uint32_t count = rd(DWC(GEVNTCOUNT)) & 0xfffc, done = 0;

	if (count == 0) {
		return 0;
	}
	if (count > EV_BYTES) {
		count = EV_BYTES;
	}
	barrier();
	dma_sync(EV_OFF, EV_BYTES);
	for (; done < count; done += 4) {
		uint32_t e = *(volatile uint32_t *)(void *)(u.dma + EV_OFF + u.ev_pos);

		u.ev_pos = (u.ev_pos + 4) % EV_BYTES;
		handle(e);
	}
	wr(DWC(GEVNTCOUNT), count);
	return count / 4;
}

/* ---- bring-up ------------------------------------------------------------------------------------------------- */
static bool
dma_alloc(void)
{
	vm_offset_t va = 0;

#if defined(__arm64__)
	u.line = 4u << ((__builtin_arm_rsr64("CTR_EL0") >> 16) & 0xf);
#else
	u.line = 64;
#endif
	/* below 4 GiB when the kernel has pages there (whatever the bank's VA64 is); anywhere else otherwise */
	if (kmem_alloc_contig(kernel_map, &va, DMA_BYTES, 0, 0xfffff, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS &&
	    kmem_alloc_contig(kernel_map, &va, DMA_BYTES, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	u.dma = (uint8_t *)va;
	u.dma_pa = kvtophys(va);
	if (u.dma_pa == 0 || kvtophys(va + DMA_BYTES - 1) != u.dma_pa + DMA_BYTES - 1) {
		return false;
	}
	bzero(u.dma, DMA_BYTES);
	dma_sync(0, DMA_BYTES);
	return true;
}

/* GDSC on, the block reset, the branch clocks and the reference clock (Linux's order: dwc3-qcom.c:949-963) */
static const uint32_t branches[] = { G_CFG_NOC, G_AGGRE, G_MASTER, G_SLEEP, G_UTMI };
#define BRANCHES        (sizeof(branches) / sizeof(branches[0]))
static uint32_t turned_on;              /* what was off and is on for us: a bit for each branch, then the reference clock and the GDSC */
#define ON_CLKREF       (1u << BRANCHES)
#define ON_GDSC         (2u << BRANCHES)

static bool
power_up(void)
{
	uint32_t v = rd(GCC(G_GDSCR));

	if ((v & 1) || !(v & (1u << 31))) {
		turned_on |= ON_GDSC;
		set_bits(GCC(G_GDSCR), 1u, 0);
		if (!wait_bits(GCC(G_CFG_GDSCR), 1u << 16, 1u << 16, 5000, 10) &&
		    !wait_bits(GCC(G_GDSCR), 1u << 31, 1u << 31, 1000, 10)) {
			hakios_say("usb: the GDSC does not power up (%08x %08x)\n", rd(GCC(G_GDSCR)), rd(GCC(G_CFG_GDSCR)));
			return false;
		}
	}
	set_bits(GCC(G_BCR), 0, 1u);
	delay(20);
	set_bits(GCC(G_BCR), 1u, 0);
	delay(20);
	for (uint32_t i = 0; i < BRANCHES; i++) {
		if (!(rd(GCC(branches[i])) & 1u)) {
			turned_on |= 1u << i;
			set_bits(GCC(branches[i]), 0, 1u);
		}
		/* a voted branch under hardware gating may read off: Linux does not wait for it either */
		if (!(rd(GCC(branches[i])) & 2u) && !wait_bits(GCC(branches[i]), 1u << 31, 0, 10000, 10)) {
			hakios_say("usb: GCC branch %#x stays off (%08x)\n", 0x39000u + branches[i], rd(GCC(branches[i])));
			return false;
		}
	}
	if (!(rd(u.tcsr + T_USB2_CLKREF) & 1u)) {
		turned_on |= ON_CLKREF;
		set_bits(u.tcsr + T_USB2_CLKREF, 0, 1u);
		delay(10);
	}
	u.powered = clocks_on();
	return u.powered;
}

/* what power_up() found off, off again, the other way round: with it on the SoC's own deep sleep does not come */
static void
power_down(void)
{
	u.powered = false;
	if (turned_on & ON_CLKREF) {
		set_bits(u.tcsr + T_USB2_CLKREF, 1u, 0);
	}
	for (uint32_t i = BRANCHES; i-- != 0;) {
		if (turned_on & 1u << i) {
			set_bits(GCC(branches[i]), 1u, 0);
		}
	}
	if (turned_on & ON_GDSC) {
		set_bits(GCC(G_GDSCR), 0, 1u);
	}
	turned_on = 0;
}

/* the M31 eUSB2 PHY: its reset, then its tables, each written and read back (Linux m31 :191-225) */
static void
phy_init(void)
{
	uint32_t bad = 0;

	wr(u.qusb, rd(u.qusb) | 1u);
	barrier();
	delay(10);
	wr(u.qusb, rd(u.qusb) & ~1u);
	barrier();
	delay(10);
	for (uint32_t i = 0; i < sizeof(m31_seq) / sizeof(m31_seq[0]); i++) {
		vm_offset_t r = M31(m31_seq[i][0]);

		wr(r, (rd(r) & ~m31_seq[i][1]) | m31_seq[i][2]);
		barrier();
		if ((rd(r) & m31_seq[i][1]) != m31_seq[i][2]) {
			bad++;
		}
	}
	hakios_say("usb: M31 PHY init: %u readback differences; ctrl0 %08x ctrl5 %08x common0 %08x ctrl2 %08x cfg0 %08x\n", bad,
	    rd(M31(0x3c)), rd(M31(0x50)), rd(M31(0x54)), rd(M31(0x64)), rd(M31(0x94)));
}

static bool
core_init(void)
{
	uint32_t id = u.snpsid >> 16, waited = 0, v, nump, ram;
	bool dwc31 = id != 0x5533;

	/* halt whatever runs (a block that was reset reads halted anyway) */
	if (rd(DWC(DCTL)) & RUN_STOP) {
		set_bits(DWC(DCTL), RUN_STOP, 0);
		wait_bits(DWC(DSTS), DEVCTRLHLT, DEVCTRLHLT, 100000, 100);
	}
	wr(DWC(DEVTEN), 0);
	wr(DWC(GEVNTSIZ), 1u << 31);
	/* the UTMI clock as the PIPE clock: high speed only, no QMP PHY (dwc3-qcom.c:668-685, at the glue's probe :994-995) */
	set_bits(QS(QS_GENERAL), 0, 1u << 8);
	delay(100);
	set_bits(QS(QS_GENERAL), 0, 1u << 0 | 1u << 3);
	delay(100);
	set_bits(QS(QS_GENERAL), 1u << 8, 0);
	/*
	 * Linux's core init order (core.c:1358-1387): the PHY interface set up (both suspend controls off: DT quirks
	 * dis_u2_susphy, dis_enblslpm; the USB3 side too, as PianoDwc3), the PHY initialised, then the soft reset -- with the
	 * device role set first (PianoDwc3: no device soft reset outside the device role).
	 */
	set_bits(DWC(GCTL), 3u << 12, 2u << 12);
	set_bits(DWC(GUSB2PHYCFG), 1u << 6 | 1u << 8, 0);
	set_bits(DWC(GUSB3PIPECTL), 1u << 17, 0);
	phy_init();
	delay(1000);
	wr(DWC(DCTL), (rd(DWC(DCTL)) & ~(RUN_STOP | 0xfu << 5)) | CSFTRST);
	while (rd(DWC(DCTL)) & CSFTRST) {
		if (waited >= (dwc31 ? 200000u : 100000u)) {
			hakios_say("usb: soft reset did not finish (dctl %08x)\n", rd(DWC(DCTL)));
			return false;
		}
		delay(dwc31 ? 20000 : 10);
		waited += dwc31 ? 20000 : 10;
	}
	if (dwc31) {
		delay(50000);
	}
	set_bits(DWC(GUSB2PHYCFG), 1u << 6 | 1u << 8, 0);
	set_bits(DWC(GUSB3PIPECTL), 1u << 17, 0);
	/* global control as Linux sets it for a device (core.c:1026-1068): no scale-down, clock gating on with PWROPT_CLK */
	v = rd(DWC(GCTL)) & ~(3u << 12 | 3u << 4 | 1u << 1);
	if (((rd(DWC(GHWPARAMS1)) >> 24) & 3) == 1) {
		v &= ~1u;
	}
	wr(DWC(GCTL), v | 2u << 12);
	/* event buffer 0, polled (its interrupt masked) */
	wr(DWC(GEVNTADRLO), (uint32_t)(u.dma_pa + EV_OFF));
	wr(DWC(GEVNTADRHI), (uint32_t)((u.dma_pa + EV_OFF) >> 32));
	wr(DWC(GEVNTSIZ), 1u << 31 | EV_BYTES);
	v = rd(DWC(GEVNTCOUNT)) & 0xfffc;
	if (v != 0) {
		wr(DWC(GEVNTCOUNT), v);
	}
	u.ev_pos = 0;
	/* high speed, address 0, NUMP from the RX FIFO (gadget.c:2956-2972), no LPM (usb2-gadget-lpm-disable) */
	ram = (rd(DWC(GHWPARAMS7)) >> 16) * ((rd(DWC(GHWPARAMS0)) >> 8) & 0xff) / 8;
	nump = ram > 40 ? (ram - 40) / 1024 : 1;
	nump = nump < 1 ? 1 : nump > 16 ? 16 : nump;
	set_bits(DWC(DCFG), 7u | 0x7fu << 3 | 0x1fu << 17 | 1u << 22, nump << 17);
	u.mps = 64;
	u.high_speed = 1;
	if (!cmd(0, C_STARTCFG, 0, 0, 0, NULL) || !ep_config(0, E_CONTROL, 64, false, 0) ||
	    !ep_config(1, E_CONTROL, 64, false, 0)) {
		return false;
	}
	for (uint32_t p = 0; p < NPHYS; p++) {
		if (!cmd(p, C_XFERRES, 1, 0, 0, NULL)) {
			return false;
		}
	}
	wr(DWC(DALEPENA), 3);
	wr(DWC(DEVTEN), 1u << 0 | 1u << 1 | 1u << 2 | 1u << 9);  /* disconnect, reset, connect done, erratic error */
	hakios_say("usb: core %08x reset in %u us; gctl %08x dcfg %08x u2phy %08x u3pipe %08x nump %u\n", u.snpsid, waited,
	    rd(DWC(GCTL)), rd(DWC(DCFG)), rd(DWC(GUSB2PHYCFG)), rd(DWC(GUSB3PIPECTL)), nump);
	/* the VBUS / session override, without which the core sees no attach (dwc3-qcom.c:252-258) */
	set_bits(QS(QS_SS_PHY), 0, 1u << 24);
	set_bits(QS(QS_HS_PHY), 0, 1u << 20 | 1u << 28);
	u.trace_left = u.trace;
	arm_setup();
	set_bits(DWC(GUSB3PIPECTL), 0, 1u << 17);      /* the USB3 side may suspend now (gadget.c:3071; dis_u2 keeps USB2's off) */
	set_bits(DWC(DCTL), 0xfu << 1 | 0xfu << 5 | 0xfu << 9, RUN_STOP);
	if (!wait_bits(DWC(DSTS), DEVCTRLHLT, 0, 100000, 100)) {
		hakios_say("usb: the core did not leave halt (dsts %08x)\n", rd(DWC(DSTS)));
	}
	u.shown = true;
	u.shows++;
	u.heard = now_us();
	return true;
}

/* the device goes away: no pull-up, the controller halted, its events off; every transfer's memory ours again */
static void
core_stop(void)
{
	if (!u.powered) {
		return;
	}
	for (uint32_t p = 0; p < NPHYS; p++) {
		xfer_end(p);                            /* (a transfer still open keeps the core from halting) */
	}
	set_bits(DWC(DCTL), RUN_STOP, 0);
	for (uint32_t t = 0; t < 500 && !(rd(DWC(DSTS)) & DEVCTRLHLT); t++) {
		wr(DWC(GEVNTCOUNT), rd(DWC(GEVNTCOUNT)) & 0xfffc);      /* ... and so do events not taken (gadget.c) */
		wait_us(100);
	}
	wr(DWC(DEVTEN), 0);
	wr(DWC(DALEPENA), 0);
	wr(DWC(GEVNTSIZ), 1u << 31);
	wr(DWC(GEVNTADRLO), 0);
	wr(DWC(GEVNTADRHI), 0);
	wr(DWC(GEVNTCOUNT), rd(DWC(GEVNTCOUNT)) & 0xfffc);
	set_bits(QS(QS_HS_PHY), 1u << 20 | 1u << 28, 0);
	set_bits(QS(QS_SS_PHY), 1u << 24, 0);
	barrier();
	u.shown = false;
	u.configured = u.address = 0;
	u.line_state = 0;
	u.from_start = false;
	u.phase = PH_IDLE;
}

/* ---- when, and the thread --------------------------------------------------------------------------------------- */
/*
 * May the pull-up be on, with power on the port for MS and this other end? A computer's ports, and those that say what they give over the
 * CC wires alone (Type-C, PD). Never beside a plug that answers over D+ and D- (DCP, Qualcomm's), and not before it is known.
 */
static bool
usb_may_show(uint32_t type, uint32_t ms)
{
	switch (type) {
	case CHARGER_SDP: case CHARGER_CDP: case CHARGER_TYPEC:
		return ms >= MS(3000);
	case CHARGER_PD: case CHARGER_PD_VERIFY: case CHARGER_PPS:
		return ms >= MS(5000);
	default:
		return false;
	}
}

static bool
registers(void)
{
	u.gcc = ml_io_map(GCC_USB_PA, 0x1000);
	u.qusb = ml_io_map(GCC_QUSB2_PA, 0x1000);
	u.tcsr = ml_io_map(TCSR_PA, 0x1000);
	u.m31 = ml_io_map(M31_PA, 0x1000);
	u.dwc = ml_io_map(DWC_PA, 0x1000);
	u.qs = ml_io_map(QS_PA, 0x1000);
	if (!u.gcc || !u.qusb || !u.tcsr || !u.m31 || !u.dwc || !u.qs) {
		hakios_say("usb: cannot map the registers\n");
		return false;
	}
	census("as found");
	return route_is_plain();
}

static bool
show(void)
{
	if (!power_up()) {
		census("power-up failed");
		power_down();
		return false;
	}
	u.snpsid = rd(DWC(GSNPSID));
	if ((u.snpsid >> 16) != 0x5533 && (u.snpsid >> 16) != 0x3331 && (u.snpsid >> 16) != 0x3332) {
		hakios_say("usb: GSNPSID %08x is not a DWC_usb3x core\n", u.snpsid);
		power_down();
		return false;
	}
	if (!core_init()) {
		core_stop();
		power_down();
		return false;
	}
	return true;
}

/* EP0's watchdog: a stage the computer gave up on */
static void
tick(void)
{
	uint64_t now = now_us();

	if ((u.phase == PH_DATA || u.phase == PH_WAIT_STATUS || u.phase == PH_STATUS) && now - u.ep0_since > 1000000) {
		xfer_end(0);
		xfer_end(1);
		arm_setup();
	} else if (u.phase == PH_SETUP && !u.ep[0].busy && now - u.ep0_since > 100000) {
		arm_setup();
	}
}

/* the link asleep or gone (DSTS.USBLNKST 3, 4) for 5 s: there is no computer, or it sleeps */
static bool
nobody(void)
{
	uint32_t link = (rd(DWC(DSTS)) >> 18) & 0xf;

	if (link != 3 && link != 4 && u.configured) {
		u.heard = now_us();
	}
	return now_us() - u.heard > MS(5000) * 1000;
}

static void
usb_thread(__unused void *arg, __unused wait_result_t wr_)
{
	uint64_t since = 0, looked = 0;
	uint32_t type = 0, failed = 0, alone = 0, reading = 0, not_before = 0;
	bool may = false;

	if (!registers() || u.level != 1 || !dma_alloc()) {
		hakios_say("usb: usb=%u: nothing is started\n", u.level);
		u.state = S_FAIL;
		thread_terminate(current_thread());
		return;
	}
	u.state = S_WAIT;
	hakios_say("usb: usb=1: the log goes to a computer when one is at the cable\n");
	while (u.state == S_WAIT || u.state == S_RUN) {
		uint64_t now = now_us();
		uint32_t n = 0;

		if (now - looked >= MS(250) * 1000) {
			uint32_t is = 0;

			looked = now;
			if (!hakios_usb_source(&is, &reading)) {
				since = 0;
				alone = 0;
			} else if (since == 0 || is != type) {
				since = now;
			}
			type = is;
			may = since != 0 && alone < 3 && reading != not_before && usb_may_show(type, (uint32_t)((now - since) / 1000));
		}
		os_atomic_store(&in_op, 1, release);
		if (u.state == S_WAIT && may && failed < 3) {
			if (show()) {
				u.state = S_RUN;
			} else if (++failed == 3) {
				hakios_say("usb: three times without success: not tried again\n");
			}
		} else if (u.state == S_RUN && (!may || nobody())) {
			if (may) {
				alone++;
				not_before = reading;           /* (a charger may have taken the computer's place: asked again first) */
				may = false;
			}
			loader_log_tap_install(NULL, 0);
			core_stop();
			power_down();
			u.state = S_WAIT;
		} else if (u.state == S_RUN) {
			n = poll_events();
			tick();
			n += pump();
		}
		os_atomic_store(&in_op, 0, release);
		delay_for_interval(u.state != S_RUN ? MS(250) : n != 0 ? 1 : u.configured ? 8 : 2, NSEC_PER_MSEC);
	}
	thread_terminate(current_thread());
}

static int
sysctl_usb SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static const char *const states[] = { "off", "starting", "no computer", "shown", "stopped", "failed" };
	char text[256];

	snprintf(text, sizeof(text), "%s%s, shown %u times, resets %u, setups %u, stalls %u, errors %u, %llu B out, %llu B in (dropped), %llu B lost",
	    states[u.state], u.configured ? " and taken" : "", u.shows, u.resets, u.setups, u.stalls, u.cmd_errors, u.in_bytes, u.out_bytes,
	    ring_drops);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_DECL(_kern_hakios);              /* (the node: battery.c) */
SYSCTL_PROC(_kern_hakios, OID_AUTO, usb, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_usb, "A", "the log over the USB cable");

void
hakios_usb_console_init(void)
{
	thread_t thread;
	vm_offset_t r = 0;

	if (!PE_parse_boot_argn("usb", &u.level, sizeof(u.level)) || (u.level != 1 && u.level != 2)) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		hakios_say("usb: usb=%u: not an SM8850 whose port is known: nothing is touched\n", u.level);
		return;
	}
	PE_parse_boot_argn("usb_trace", &u.trace, sizeof(u.trace));
	u.line_coding[1] = 0xc2;                        /* 115200 8N1, only reported */
	u.line_coding[2] = 0x01;
	u.line_coding[6] = 8;
	u.state = S_UP;
	if (u.level == 1) {
		if (kmem_alloc(kernel_map, &r, RING_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			u.state = S_FAIL;
			return;
		}
		ring = (char *)r;
	}
	if (kernel_thread_start(usb_thread, NULL, &thread) != KERN_SUCCESS) {
		u.state = S_FAIL;
		return;
	}
	thread_deallocate(thread);
}

/*
 * From loader_return() (the end of a run, a panic), the last thing before the jump: the other processors are off. What the ring still holds goes out -- a panic's text -- for two
 * seconds at most and only when the thread was not inside the controller; then the core is halted: it must not write to memory that
 * is somebody else's in a moment.
 */
void
hakios_usb_quiesce(void)
{
	uint64_t until;
	uint32_t was = u.state;

	if (was != S_RUN && was != S_WAIT && was != S_UP) {
		return;
	}
	u.quiet = true;
	u.state = S_STOP;                       /* (a panic in here comes back: not a second time) */
	if (was == S_RUN && os_atomic_load(&in_op, acquire) == 0) {
		until = now_us() + 2000000;
		while (now_us() < until && u.configured && (u.line_state & 1) && (ring_used() != 0 || u.ep[P_IN].busy)) {
			poll_events();
			pump();
		}
	}
	core_stop();
}
