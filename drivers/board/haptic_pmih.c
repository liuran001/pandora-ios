/*
 * The vibration motor of the Xiaomi 17 Pro (pandora): a linear resonant actuator driven by the haptics module of the
 * PMIH010x PMIC itself (Qualcomm's "HAP530_HV"), reached over SPMI: no I2C chip, no firmware. Three peripherals of slave 7
 * on the arbiter's second bus: 0xf0 the driver stage (CFG), 0xf1 the pattern generator (PTN), 0xf2 the boost (HBST, which
 * follows the module by itself and is only read here).
 *
 * From Android's device tree of this phone (dtbo, qcom,hv-haptics@f000 of qcom,pmih010x@7):
 *
 *   qcom,lra-period-us 5714 (175 Hz), qcom,vmax-mv 1250 (what a steady vibration is driven with), the effects (click, tick
 *   ...) as two to six periods at full amplitude with qcom,wf-vmax-mv 3600, auto-resonance and brake off
 *
 * and the registers and their order from the driver Linux has for the module (drivers/input/misc/qcom-spmi-haptics.c, as
 * sent to the list 2026-06-16), checked against Qualcomm's own (qcom-hv-haptics.c).
 *
 *   a tap         2 (sharp) or 3 (dull) samples into the FIFO, one a period of the motor, at 3600 mV at most, and silent ones up
 *                 to FIFO_LEAST after them. It ends by itself, the FIFO being empty. The owner's two tries (2026-12-22): 2 and 3
 *                 alone did not move the motor at all, and 6, HyperOS's own heavy click (effect 5), was far too strong. Half
 *                 the length is not from too strong to nothing: the module seems not to start on so few samples.
 *                 haptic_sharp=N, haptic_dull=N: other lengths (1 to 8); haptic_even=N: how much more alike weak and strong
 *                 taps are than Darwin's (3: a third of its difference in dB; 1: as Darwin's, 8 at most)
 *                 haptic_brake=1: two periods turned round after it (the samples are signed), to take off some of what the
 *                 motor rings on with; HyperOS has the brake off for these. It plays its strongest through SoundWire, at up
 *                 to 8000 mV (qcom,custom_vmax_mv)
 *   a vibration   DIRECT_PLAY, one amplitude until it is stopped, auto-resonance on, at 1250 mV at most
 *
 * Nothing here is done unless a boot-arg asks for it (the same `haptic' as the other motor drivers', which leave this
 * board to this one):
 *
 *   haptic=1   a look, reading only: the channels and who may write through them, the revisions, the registers (and 2)
 *   haptic=3   ... and the module set up as above, every write read back. Nothing moves.
 *   haptic=4   ... and one tap and one vibration of 300 ms, with what the module says of them (the motor's impedance too)
 *   haptic=5   set up, and the motor for Darwin until the run ends (/dev/hakios-haptic, as board/haptic_cs40l26.c has it:
 *              a waveform of Darwin's is a tap, one that goes on a vibration; as strong and as sharp as Darwin's,
 *              board/haptic_feel.h)
 *   haptic=6   4 and then 5
 *
 * Writing to a PMIC is not like writing anywhere else (board/torch.c): every write goes through put(), which takes only the
 * registers of a list, never a voltage above 3600 mV (haptic_mv=N: another for the taps, 6000 at most), only through a channel the arbiter still says is this module's and
 * ours; what can be read back is. Any surprise ends the driver for the run with the motor off.
 *
 * Limits, whatever asks: no vibration longer than HAPTIC_MAX_MS and a budget over time (HEAT_MAX_US); a watchdog that is not
 * this driver's thread; a short circuit of the module's or the PMIC's temperature alarm end it. At the run's end (and on a
 * panic's way out) the motor is off and the registers are as they were found.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "haptic_feel.h"

void hakios_haptic_pmih_init(void);
void hakios_haptic_pmih_quiesce(void);

extern void HakiosHapticsReady(void);           /* iokit/Kernel/BoardHaptics.cpp */
extern void HakiosHapticsGone(void);

static uint32_t level;
static bool broken, leaving;
static bool writing;                            /* a write is on its way (see send()) */

HAKIOS_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             hakios_wait_ms((ms), leaving)   /* (spun on the way out) */

#include "spmi.h"

/* ---- the module ------------------------------------------------------------------------------------ */

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral */
	uint16_t        channel;
	bool            found, writable;
	vm_offset_t     write;          /* its write channel, mapped (not the boost's, not the alarm's) */
};
static struct peripheral cfg = { .name = "the haptics module (CFG)", .id = 0x7f0 };
static struct peripheral ptn = { .name = "its pattern generator (PTN)", .id = 0x7f1 };
static struct peripheral hbst = { .name = "its boost (HBST)", .id = 0x7f2 };
static struct peripheral hot = { .name = "the PMIC's temperature alarm", .id = 0x70a };

static struct hakios_spmi arb;

#define REVISION1               0x00            /* ... and 0x01, the major one: 5 is HAP530_HV, in CFG and in PTN */
#define HAP530                  5

/* CFG */
#define CFG_HPWR_INTF           0x0b            /* [1:0]: 0 the supply is off, 3 it is ready */
#define CFG_FAULT_STATUS        0x0c
#define  FAULT_SHORT            0x04
#define  FAULT_AUTORES          0x02
#define  FAULT_SUPPLY           0x01            /* the supply was not ready */
#define CFG_IMPEDANCE           0x0e            /* the motor's, while it plays, 200 mOhm a step */
#define CFG_INT_RT_STS          0x10
#define CFG_EN_CTL              0x46            /* [7] */
#define CFG_VMAX                0x48            /* 50 mV a step */
#define CFG_SPMI_PLAY           0x4c            /* [7] play, [2:0] what: 0 the FIFO, 1 DIRECT_PLAY */
#define  PLAY                   0x80
#define  PLAY_FIFO              0x00
#define  PLAY_DIRECT            0x01
#define CFG_TLRA_OL_HIGH        0x5c            /* the motor's period, 5 us a step: [3:0] and the next, 8 bits */
#define CFG_TLRA_OL_LOW         0x5d
#define CFG_DRV_DUTY            0x60
#define CFG_ZX_WIND             0x62
#define CFG_AUTORES             0x63            /* [7] on */
#define CFG_FAULT_CLR           0x66
#define  FAULT_CLR_ALL          0x17
#define CFG_RAMP_DN_CFG2        0x86
/* PTN */
#define PTN_FIFO_PLAY_RATE      0x24            /* [3:0]: 0 one sample a period of the motor */
#define PTN_DIRECT_PLAY         0x26            /* the amplitude */
#define PTN_FIFO_EMPTY_CFG      0x2a
#define PTN_FIFO_DIN_1B         0x2c            /* a sample into the FIFO */
#define PTN_MEM_OP_ACCESS       0x2d            /* [0] the FIFO emptied: 1, then 0 */
#define PTN_MMAP_FIFO           0xa0            /* [7] there is a FIFO, [6:0] of so many times 64 bytes (less one) */
#define  MMAP_FIFO_EXISTS       0x80

#define LRA_PERIOD_US           5714
#define VIBRATION_MV            1250
#define TAP_MV                  3600            /* the most ever written, but for haptic_mv */
#define TAP_MV_MOST             6000            /* ... which may be this: HyperOS's own go to 8000 on this motor */
static uint32_t tap_mv = TAP_MV, brakes = 0;    /* haptic_mv, haptic_brake */
#define VMAX_CODE(mv)           ((uint8_t)((mv) / 50))
#define AUTORES_CFG             (10 << 2 | 1)   /* after 10 half periods, within 25 % */

#define BRAKE_PERIODS           2
#define FIFO_LEAST              8       /* samples: a tap of fewer is made as long with silence (HyperOS's shortest that are known to play have 4) */

#define ALARM_SUBTYPE           0x05
#define ALARM_STATUS            0x08

/* what may be written, whether it reads back as written, and how it was found (put back at the end) */
#define KEEPS(peripheral, r)     { .p = &peripheral, .reg = (r), .reads_back = true }
#define DOES(peripheral, r)      { .p = &peripheral, .reg = (r), .reads_back = false }
static struct writable {
	struct peripheral *p;
	uint8_t         reg;
	bool            reads_back;
	bool            known;          /* `was' is what the module had before this driver */
	uint8_t         was;
	bool            set;            /* `now' is what it has: not written again */
	uint8_t         now;
} writables[] = {
	/* (in the order they are put back in: the module's enable last) */
	KEEPS(cfg, CFG_VMAX), KEEPS(cfg, CFG_TLRA_OL_HIGH), KEEPS(cfg, CFG_TLRA_OL_LOW), KEEPS(cfg, CFG_DRV_DUTY),
	KEEPS(cfg, CFG_ZX_WIND), KEEPS(cfg, CFG_AUTORES), KEEPS(cfg, CFG_RAMP_DN_CFG2),
	KEEPS(ptn, PTN_FIFO_PLAY_RATE), KEEPS(ptn, PTN_DIRECT_PLAY), KEEPS(ptn, PTN_FIFO_EMPTY_CFG),
	KEEPS(ptn, PTN_MMAP_FIFO), KEEPS(cfg, CFG_EN_CTL),
	/* (these do something: written each time, not put back) */
	DOES(cfg, CFG_SPMI_PLAY), DOES(cfg, CFG_FAULT_CLR), DOES(ptn, PTN_FIFO_DIN_1B),
	DOES(ptn, PTN_MEM_OP_ACCESS),
};
#define WRITABLES               (sizeof(writables) / sizeof(writables[0]))

static void
lock(void)
{
	if (!leaving) {
		hakios_spmi_lock();
	}
}

static void
unlock(bool locked)
{
	if (locked) {
		hakios_spmi_unlock();
	}
}

/* `count' (1 to 8) registers from `reg' on; one the arbiter drops is asked for again. NULL, or what went wrong. */
static const char *
spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = "no channel";

	for (int tries = 0; p->found && tries < 3; tries++) {
		bool locked = !leaving;

		lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&arb, p->channel), reg, bytes, count);
		unlock(locked);
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

/*
 * One byte written, made (a dropped one has not been). `last' is for the way out alone: the run's end sets `leaving' and
 * waits for `writing' to clear, so that nothing of the thread's lands after the motor was switched off (each looks at the
 * other's after setting its own: one of them sees it).
 */
static const char *
send(const struct peripheral *p, uint8_t reg, uint8_t value, bool last)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		bool locked = !leaving;

		lock();
		__atomic_store_n(&writing, true, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && !last) {
			problem = "the run is ending";
		} else {
			problem = hakios_spmi_write(p->write, reg, value);
		}
		__atomic_store_n(&writing, false, __ATOMIC_SEQ_CST);
		unlock(locked);
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

/* the channel is there, ours to write through, and still that peripheral's */
static bool
ours(const struct peripheral *p)
{
	return p->found && p->writable && p->write != 0 && SPMI_ID_OF(hakios_spmi_channel_map(&arb, p->channel)) == p->id;
}

/*
 * The motor off, whatever went before: play cleared, then the module's enable, each written with nothing read first, both
 * read back, a few times until they read off.
 */
static bool
motor_off(void)
{
	uint8_t play = 0xff, enable = 0xff;

	if (!ours(&cfg)) {
		return false;
	}
	for (int tries = 0; tries < 5; tries++) {
		(void)send(&cfg, CFG_SPMI_PLAY, 0, true);
		(void)send(&cfg, CFG_EN_CTL, 0, true);
		if (spmi_read(&cfg, CFG_SPMI_PLAY, &play, 1) == NULL && spmi_read(&cfg, CFG_EN_CTL, &enable, 1) == NULL &&
		    !(play & PLAY) && !(enable & 0x80)) {
			return true;
		}
		wait_ms(2);
	}
	say("haptic: THE MOTOR IS NOT SEEN TO GO OFF: play %#x, enable %#x\n", play, enable);
	return false;
}

static void
give_up(const char *why)
{
	if (!broken && !leaving) {
		broken = true;
		say("haptic: %s: the module is switched off%s and nothing more is done\n", why, motor_off() ? "" : " (NOT SEEN)");
	}
}

static bool
put(const struct peripheral *p, uint8_t reg, uint8_t value)
{
	struct writable *w = NULL;
	const char *problem;
	uint8_t back = 0;

	for (unsigned i = 0; i < WRITABLES; i++) {
		if (writables[i].p == p && writables[i].reg == reg) {
			w = &writables[i];
		}
	}
	if (broken || leaving) {
		return false;
	}
	if (w == NULL || !ours(p) || (reg == CFG_VMAX && p == &cfg && value > VMAX_CODE(tap_mv))) {
		say("haptic: %#x of %s <- %#x is not to be written\n", reg, p->name, value);
		give_up("a write that may not be made");
		return false;
	}
	if (w->set && w->now == value) {
		return true;
	}
	if (w->reads_back && !w->known) {
		if ((problem = spmi_read(p, reg, &w->was, 1)) != NULL) {
			say("haptic: reading %#x of %s: %s\n", reg, p->name, problem);
			give_up("a read that failed");
			return false;
		}
		w->known = true;
	}
	w->set = false;
	if ((problem = send(p, reg, value, false)) != NULL ||
	    (w->reads_back && (problem = spmi_read(p, reg, &back, 1)) != NULL)) {
		if (!leaving) {
			say("haptic: %#x of %s <- %#x: %s\n", reg, p->name, value, problem);
			give_up("a write that failed");
		}
		return false;
	}
	if (w->reads_back && back != value) {
		say("haptic: %#x of %s <- %#x, but it reads %#x\n", reg, p->name, value, back);
		give_up("a register that did not read back as written");
		return false;
	}
	w->set = w->reads_back;
	w->now = value;
	return true;
}

/* ---- looking --------------------------------------------------------------------------------------- */

static void
find_channel(struct peripheral *p)
{
	for (uint32_t n = 0; n < arb.channels; n++) {
		uint32_t map = hakios_spmi_channel_map(&arb, n), owner;

		if (map == 0 || SPMI_ID_OF(map) != p->id) {
			continue;
		}
		owner = hakios_spmi_channel_owner(&arb, n);
		say("haptic: channel %u of the second bus is %s (%#x); written by system %u%s\n", n, p->name, p->id, owner,
		    owner == arb.system ? ", which is us" : "");
		if (!p->found || owner == arb.system) {
			p->found = true;
			p->channel = (uint16_t)n;
			p->writable = owner == arb.system;
		}
	}
	if (!p->found) {
		say("haptic: no channel of the second bus is %s (%#x)\n", p->name, p->id);
	}
}

static void
show_registers(const struct peripheral *p, unsigned to)
{
	uint8_t r[8];
	char line[200];

	for (unsigned base = 0; p->found && base < to; base += 0x20) {
		int n = snprintf(line, sizeof(line), "haptic: %x, 0x%02x:", p->id, base);

		for (unsigned i = 0; i < 0x20; i += 8) {
			if (spmi_read(p, (uint8_t)(base + i), r, 8) != NULL) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " (unreadable)");
				continue;
			}
			for (unsigned j = 0; j < 8; j++) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " %02x", r[j]);
			}
		}
		say("%s\n", line);
	}
}

/* what the module and its boost say of themselves while something is played: the first few times (is the motor driven at all?) */
static void
show_playing(const char *what)
{
	uint8_t c[8] = { 0 }, b[8] = { 0 }, on = 0, volts = 0, play = 0;
	static unsigned told;

	if (told >= 12) {
		return;
	}
	told++;
	(void)spmi_read(&cfg, 0x08, c, 8);
	(void)spmi_read(&hbst, 0x08, b, 8);
	(void)spmi_read(&cfg, CFG_EN_CTL, &on, 1);
	(void)spmi_read(&cfg, CFG_VMAX, &volts, 1);
	(void)spmi_read(&cfg, CFG_SPMI_PLAY, &play, 1);
	say("haptic: %s, while it plays: enable %#x, %u mV, play %#x; module %02x %02x %02x %02x %02x %02x %02x %02x, boost %02x %02x %02x %02x "
	    "%02x %02x %02x %02x\n", what, on, volts * 50u, play, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], b[0], b[1], b[2], b[3], b[4],
	    b[5], b[6], b[7]);
}

static bool hot_guards;                         /* the alarm is there and said "all is well" at the start */

static unsigned
hot_stage(void)
{
	uint8_t subtype = 0, status = 0;

	if (!hot.found || spmi_read(&hot, ALARM_SUBTYPE, &subtype, 1) != NULL || spmi_read(&hot, ALARM_STATUS, &status, 1) != NULL) {
		return 0;
	}
	return subtype == 0x08 ? status & 0x03 : (status >> 4) & 0x07;
}

/* the channels and who the module is: true for the one this driver knows */
static bool
module_answers(void)
{
	uint8_t c[2] = { 0, 0 }, p[2] = { 0, 0 }, b[2] = { 0, 0 };
	unsigned stage;

	find_channel(&cfg);
	find_channel(&ptn);
	find_channel(&hbst);
	find_channel(&hot);
	if (spmi_read(&cfg, REVISION1, c, 2) != NULL || spmi_read(&ptn, REVISION1, p, 2) != NULL) {
		say("haptic: the module cannot be read\n");
		return false;
	}
	(void)spmi_read(&hbst, REVISION1, b, 2);
	say("haptic: the module says revision %u.%u, its pattern generator %u.%u, its boost %u.%u%s\n", c[1], c[0], p[1], p[0], b[1],
	    b[0], c[1] == HAP530 && p[1] == HAP530 ? ": a HAP530_HV" : ": NOT THE HAP530_HV THIS DRIVER KNOWS, left alone");
	stage = hot_stage();
	hot_guards = hot.found && stage == 0;
	say("haptic: the PMIC's temperature alarm: %s, stage %u\n", hot.found ? "read" : "not found", stage);
	return c[1] == HAP530 && p[1] == HAP530;
}

/* ---- playing ---------------------------------------------------------------------------------------- */

#define HAPTIC_MAX_MS           1000
#define GUARD_MS                (HAPTIC_MAX_MS + 250)
#define SUPPLY_FAULTS           5               /* so many in a row, and it is given up on */

static thread_call_t guard_call;
static volatile uint64_t guarded_us;            /* when a vibration was started; 0: none */
static unsigned faults, supply_faults;

static void
guard_fired(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t began = guarded_us;

	if (began != 0 && !leaving && !broken && now_us() - began >= GUARD_MS * 1000ull) {
		give_up("THE WATCHDOG: the motor was not stopped in time");
	}
}

/* The flags of what was played: false, and the module given up on, for one that is not to be played on with. */
static bool
healthy(const char *when)
{
	uint8_t fault = 0;
	const char *problem;

	if (broken || leaving) {
		return false;
	}
	if ((problem = spmi_read(&cfg, CFG_FAULT_STATUS, &fault, 1)) != NULL) {
		say("haptic: %s: the flags: %s\n", when, problem);
		give_up("the flags could not be read");
		return false;
	}
	if (fault != 0 && ++faults <= 20) {
		say("haptic: %s: the module's flags are %#x:%s%s%s\n", when, fault, fault & FAULT_SHORT ? " SHORT CIRCUIT" : "",
		    fault & FAULT_SUPPLY ? " the supply was not ready" : "", fault & FAULT_AUTORES ? " no resonance found" : "");
	}
	supply_faults = fault & FAULT_SUPPLY ? supply_faults + 1 : 0;
	if ((fault & FAULT_SHORT) || supply_faults >= SUPPLY_FAULTS) {
		give_up("a fault");
		return false;
	}
	if (hot_guards && hot_stage() != 0) {
		give_up("the PMIC is hot");
		return false;
	}
	return true;
}

static bool
motor_stop(void)
{
	uint8_t play = 0xff;

	for (int tries = 0; tries < 3; tries++) {
		if (!put(&cfg, CFG_SPMI_PLAY, 0)) {
			return false;
		}
		if (spmi_read(&cfg, CFG_SPMI_PLAY, &play, 1) == NULL && !(play & PLAY)) {
			guarded_us = 0;
			thread_call_cancel(guard_call);
			return true;
		}
	}
	give_up("the motor does not stop");
	return false;
}

/*
 * The highest voltage, with nothing playing. The supply follows it: 0 (off) or 3 (ready) before it is played with, and
 * the module switched off and on again if it is neither for long, as Qualcomm's driver does.
 */
static bool
set_vmax(uint32_t mv)
{
	uint8_t supply = 0;

	if (!put(&cfg, CFG_VMAX, VMAX_CODE(mv))) {
		return false;
	}
	for (int tries = 0; tries < 10; tries++) {
		if (spmi_read(&cfg, CFG_HPWR_INTF, &supply, 1) == NULL && ((supply & 3) == 0 || (supply & 3) == 3)) {
			return true;
		}
		wait_ms(1);
	}
	say("haptic: the supply does not settle at %u mV (%#x): the module off and on\n", mv, supply);
	if (!put(&cfg, CFG_EN_CTL, 0)) {
		return false;
	}
	wait_ms(1);
	return put(&cfg, CFG_EN_CTL, 0x80);
}

/*
 * How much weaker than the strongest a haptic of Darwin's is played here: a third of what the common curve says. This module's
 * taps are at 3600 mV at most, under half of what HyperOS gives the same motor, and most of iOS's are 11 to 24 dB down on that curve.
 */
static uint32_t sharp_periods = 2, dull_periods = 3, even = 3;

static unsigned
felt_weaker(unsigned peak)
{
	return feel_attenuation(peak) / even;
}

/* `most' weaker by so many quarters of a dB; never nothing */
static uint8_t
weakened(uint32_t most, unsigned quarter_db)
{
	uint32_t v = most << 16;

	for (unsigned i = 0; i < quarter_db; i++) {
		v = (uint32_t)((uint64_t)v * 63676 >> 16);      /* 10^(-1/80) */
	}
	v = (v + 0x8000) >> 16;
	return (uint8_t)(v == 0 ? 1 : v);
}

/* the brake, in hundredths of what drove the tap, a period each */
static const uint8_t brake[BRAKE_PERIODS] = { 100, 60 };

/* `periods' of the motor at that strength and the brake, and it ends by itself */
static bool
play_tap(unsigned periods, unsigned weaker)
{
	uint8_t sample = weakened(0x7f, weaker);

	if (!motor_stop() || !put(&cfg, CFG_AUTORES, AUTORES_CFG) || !set_vmax(tap_mv) || !put(&ptn, PTN_FIFO_PLAY_RATE, 0) ||
	    !put(&ptn, PTN_MEM_OP_ACCESS, 1) || !put(&ptn, PTN_MEM_OP_ACCESS, 0)) {
		return false;
	}
	for (unsigned i = 0; i < periods; i++) {
		if (!put(&ptn, PTN_FIFO_DIN_1B, sample)) {
			return false;
		}
	}
	for (unsigned i = 0; brakes != 0 && i < BRAKE_PERIODS; i++) {
		if (!put(&ptn, PTN_FIFO_DIN_1B, (uint8_t)-(int)(sample * brake[i] / 100u))) {
			return false;
		}
	}
	for (unsigned i = periods + (brakes != 0 ? BRAKE_PERIODS : 0); i < FIFO_LEAST; i++) {
		if (!put(&ptn, PTN_FIFO_DIN_1B, 0)) {
			return false;
		}
	}
	return put(&ptn, PTN_FIFO_EMPTY_CFG, 0) && put(&cfg, CFG_FAULT_CLR, FAULT_CLR_ALL) &&
	       put(&cfg, CFG_SPMI_PLAY, PLAY | PLAY_FIFO);
}

/* a vibration, until motor_stop() */
static bool
play_on(unsigned weaker)
{
	uint64_t deadline;

	if (!motor_stop() || !put(&cfg, CFG_AUTORES, 0x80 | AUTORES_CFG) || !set_vmax(VIBRATION_MV) ||
	    !put(&ptn, PTN_DIRECT_PLAY, weakened(0xff, weaker)) || !put(&cfg, CFG_FAULT_CLR, FAULT_CLR_ALL)) {
		return false;
	}
	guarded_us = now_us();
	clock_interval_to_deadline(GUARD_MS + 1, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(guard_call, deadline);
	return put(&cfg, CFG_SPMI_PLAY, PLAY | PLAY_DIRECT);
}

/* the module set up and enabled, nothing playing */
static bool
set_up(void)
{
	uint8_t fifo = 0;

	if (!put(&cfg, CFG_SPMI_PLAY, 0) || !put(&cfg, CFG_TLRA_OL_HIGH, (LRA_PERIOD_US / 5) >> 8) ||
	    !put(&cfg, CFG_TLRA_OL_LOW, (LRA_PERIOD_US / 5) & 0xff) || !put(&cfg, CFG_DRV_DUTY, 0xc0 | 2 << 3 | 5) ||
	    !put(&cfg, CFG_ZX_WIND, 3 << 4 | 2) || !put(&cfg, CFG_AUTORES, 0x80 | AUTORES_CFG) || !put(&cfg, CFG_RAMP_DN_CFG2, 1) ||
	    !put(&cfg, CFG_VMAX, VMAX_CODE(VIBRATION_MV))) {
		return false;
	}
	/* (a FIFO that is there already is long enough at its least, 64 bytes) */
	if (spmi_read(&ptn, PTN_MMAP_FIFO, &fifo, 1) != NULL ||
	    (!(fifo & MMAP_FIFO_EXISTS) && !put(&ptn, PTN_MMAP_FIFO, MMAP_FIFO_EXISTS | (8192 / 64 - 1)))) {
		give_up("the FIFO could not be set up");
		return false;
	}
	wait_ms(1);             /* (500 us before it is enabled, or the voltage may overshoot) */
	if (!put(&cfg, CFG_EN_CTL, 0x80)) {
		return false;
	}
	say("haptic: the module is set up: period %u us, %u mV for a vibration, %u mV for a tap, the FIFO as %#x\n", LRA_PERIOD_US,
	    VIBRATION_MV, tap_mv, fifo & MMAP_FIFO_EXISTS ? fifo : MMAP_FIFO_EXISTS | (8192 / 64 - 1));
	return true;
}

/* haptic=4: a tap and a vibration, and what the module says of them */
static bool
test(void)
{
	uint8_t s[8];

	say("haptic: test: ONE TAP (3 periods)\n");
	if (!play_tap(3, 0)) {
		return false;
	}
	wait_ms(8);
	if (spmi_read(&cfg, 0x08, s, 8) == NULL) {
		say("haptic: test: while it plays: supply %#x, flags %#x, the motor %u mOhm\n", s[3], s[4], s[6] * 200);
	}
	wait_ms(30);
	if (!motor_stop() || !healthy("after the tap")) {
		return false;
	}
	wait_ms(1000);
	say("haptic: test: ONE VIBRATION (300 ms)\n");
	if (!play_on(0)) {
		return false;
	}
	for (int i = 0; i < 3; i++) {
		wait_ms(100);
		if (spmi_read(&cfg, 0x08, s, 8) == NULL) {
			say("haptic: test: while it plays: supply %#x, flags %#x, the motor %u mOhm\n", s[3], s[4], s[6] * 200);
		}
	}
	if (!motor_stop() || !healthy("after the vibration")) {
		return false;
	}
	say("haptic: test: done: were a tap and a vibration felt?\n");
	return true;
}

/* ---- the motor for Darwin (as board/haptic_cs40l26.c) ------------------------------------------------- */

#define ACTIVE_US               30000           /* a write that was not silence counts for this long */
#define SILENT_BELOW            256             /* of 32768: samples no larger are silence */
#define TAP_US                  60000           /* longer than this, and it is a vibration, not a tap */
#define SETTLE_US               4000            /* how long Darwin's waveform is heard before the tap starts */
#define PITCH_SETTLE_US         10000           /* ... and at most this long until its pitch is known */
#define PITCH_HEARD             1440            /* the pitch is that of its first 30 ms (48000 samples a second) */
#define DULL_HZ                 130             /* a tap of a lower pitch than this is a dull one */
#define PERIODS_MOST            8               /* the longest tap a boot-arg may ask for */
#define TAP_ENDS_US             ((PERIODS_MOST + BRAKE_PERIODS + 2) * LRA_PERIOD_US)    /* any tap is over by then */
#define RELEVEL_US              12000           /* a vibration's strength followed this often, */
#define RELEVEL_STEP            4               /* in steps of 1 dB at least */
#define HEAT_MAX_US             6000000         /* vibration in all, paid back at half of the time that passes */
#define TOLD_EVENTS             100

static volatile uint64_t heard_us, quiet_us, onset_us;  /* the last write that was not silence, that was, the waveform's first */
static volatile uint32_t heard_peak, heard_now, heard_hz;
static struct feel_pitch pitch;                 /* (the audio server's thread's) */
static uint64_t written_frames;
static unsigned taps, loops, capped;

/* From the audio server's I/O thread: never waits. */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
		}
		written_frames += (uint64_t)bytes / 2;
		if (peak > SILENT_BELOW) {
			uint64_t now = now_us();

			if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
				onset_us = now;
				heard_peak = 0;
				heard_hz = 0;
				pitch = (struct feel_pitch){ 0 };
			}
			heard_us = now;
			if (peak > heard_peak) {
				heard_peak = peak;
			}
			heard_now = peak;
			if (pitch.at < PITCH_HEARD) {
				for (unsigned i = 0; i < bytes / 2; i++) {
					feel_pitch_add(&pitch, samples[i]);
				}
				heard_hz = feel_pitch_hz(&pitch, 48000);
			}
		} else {
			quiet_us = now_us();
		}
	}
	return error;
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t since = 0, rest_until = 0, last_look = 0, tap_onset = 0, relevelled = 0, heat = 0, last = now_us();
	unsigned strength = 0;
	bool ended = true;                      /* the tap played last has been seen to its end */
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: THE MOTOR PLAYS WHAT DARWIN PLAYS ON ITS ACTUATOR (/dev/hakios-haptic) from here on, until the run ends: "
	    "taps as %u or %u periods%s, as strong and as sharp as Darwin's\n", sharp_periods, dull_periods,
	    brakes != 0 ? " and a brake" : "");
	HakiosHapticsReady();           /* the service Darwin's haptic server waits for (iokit/Kernel/BoardHaptics.cpp) */
	while (!broken && !leaving) {
		uint64_t now = now_us(), passed = now - last;
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;

		last = now;
		heat = state == LOOP ? heat + passed : heat > passed / 2 ? heat - passed / 2 : 0;
		if (!ended && state != LOOP && now - since >= TAP_ENDS_US) {
			ended = true;
			if (!motor_stop() || !healthy("after a tap")) {
				break;
			}
		}
		switch (state) {
		case IDLE:
		case TAP:
			/* a waveform of Darwin's that has begun (after a pause: each tap of a series is one) is a tap */
			if (active && onset_us != tap_onset && now - onset_us >= SETTLE_US &&
			    (heard_hz != 0 || now - onset_us >= PITCH_SETTLE_US)) {
				uint32_t hz = heard_hz, peak = heard_peak;
				/* (no pitch within 10 ms: a wave longer than that, dull -- unless it is over already: short is sharp) */
				bool dull = hz < DULL_HZ && (hz != 0 || quiet_us < onset_us);

				tap_onset = onset_us;
				strength = felt_weaker(peak);
				if (!play_tap(dull ? dull_periods : sharp_periods, strength)) {
					break;
				}
				state = TAP;
				since = now;
				ended = false;
				wait_ms(5);
				show_playing("a tap");
				if (++taps + loops <= TOLD_EVENTS) {
					say("haptic: tap %u: Darwin's waveform peaks at %u of 32768, %u Hz: %s, weaker by %u quarters of a dB\n",
					    taps, peak, hz, dull ? "dull" : "sharp", strength);
				}
				break;
			}
			if (state == IDLE) {
				break;
			}
			/* one that goes on without a pause: a vibration */
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				strength = felt_weaker(heard_now);
				if (play_on(strength)) {
					state = LOOP;
					relevelled = now;
					wait_ms(20);
					show_playing("a vibration");
					if (++loops + taps <= TOLD_EVENTS) {
						say("haptic: vibration %u: Darwin goes on playing (peak %u), %u ms at most\n", loops, heard_now,
						    HAPTIC_MAX_MS);
					}
				}
			} else if (!active && now - since > TAP_US) {
				state = IDLE;
			}
			break;
		case LOOP:
			if (!active || now - since > HAPTIC_MAX_MS * 1000ull || heat > HEAT_MAX_US) {
				bool cut = active;

				if (cut) {
					capped++;
					rest_until = now + (heat > HEAT_MAX_US ? 2 : 1) * HAPTIC_MAX_MS * 1000ull;
				}
				if (motor_stop() && healthy("after a vibration")) {
					state = cut ? REST : IDLE;
					if (taps + loops <= TOLD_EVENTS + 1) {
						say("haptic: vibration %u: %s after %llu ms\n", loops, cut ? "CUT at the limit" :
						    "Darwin stopped, and so does the motor", (now - since) / 1000);
					}
				}
			} else if (now - relevelled >= RELEVEL_US) {
				unsigned weaker = felt_weaker(heard_now);

				if (weaker >= strength + RELEVEL_STEP || strength >= weaker + RELEVEL_STEP) {
					relevelled = now;
					strength = weaker;
					(void)put(&ptn, PTN_DIRECT_PLAY, weakened(0xff, weaker));
				}
			}
			break;
		case REST:
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}
		if (state == LOOP && now - last_look > 50000) {
			last_look = now;
			(void)healthy("while playing");
		}
		wait_ms(4);
	}
	if (!leaving) {
		say("haptic: the motor is given up on (%u taps and %u vibrations played, %u cut at %u ms)\n", taps, loops, capped,
		    HAPTIC_MAX_MS);
		HakiosHapticsGone();
	}
}

/* ---- the start --------------------------------------------------------------------------------------- */

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	say("haptic: level %u on the PMIH010x's haptics module: %s\n", level, level < 3 ? "a look, reading only" :
	    level == 3 ? "set up, nothing played" : level == 4 ? "one tap and one vibration" : level == 5 ? "the motor for Darwin" :
	    "one tap and one vibration, then the motor for Darwin");
	guard_call = thread_call_allocate(guard_fired, NULL);
	if (!hakios_spmi_map_bus1(&arb)) {
		say("haptic: the PMIC arbiter's second bus cannot be reached (version %#x; version 8 and the SoC file's cnfg-bus1 "
		    "wanted): nothing done\n", arb.version);
		goto out;
	}
	if (!module_answers()) {
		goto out;
	}
	if (level != 5) {
		show_registers(&cfg, 0x100);
		show_registers(&ptn, 0x100);
		show_registers(&hbst, 0x80);
	}
	if (level < 3) {
		goto out;
	}
	if (!cfg.writable || !ptn.writable) {
		say("haptic: the channels are not ours to write through: nothing written\n");
		goto out;
	}
	cfg.write = hakios_spmi_map_write(&arb, cfg.channel);
	ptn.write = hakios_spmi_map_write(&arb, ptn.channel);
	if (!set_up()) {
		goto out;
	}
	if (level == 6) {
		say("haptic: as it is set up:\n");
		show_registers(&cfg, 0x100);
		show_registers(&hbst, 0x80);
	}
	if ((level == 3 || level == 5 || test()) && level >= 5) {
		serve();
	}
out:
	say("haptic: done\n");
	thread_terminate(current_thread());
}

void
hakios_haptic_pmih_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("haptic", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_HAPTIC_PMIH010X)) {
		level = 0;      /* (quietly: board/haptic.c says what a board without any has) */
		return;
	}
	if (level > 6) {
		level = 6;
	}
	PE_parse_boot_argn("haptic_brake", &brakes, sizeof(brakes));
	if (PE_parse_boot_argn("haptic_sharp", &sharp_periods, sizeof(sharp_periods))) {
		sharp_periods = sharp_periods < 1 ? 1 : sharp_periods > PERIODS_MOST ? PERIODS_MOST : sharp_periods;
	}
	if (PE_parse_boot_argn("haptic_dull", &dull_periods, sizeof(dull_periods))) {
		dull_periods = dull_periods < 1 ? 1 : dull_periods > PERIODS_MOST ? PERIODS_MOST : dull_periods;
	}
	if (PE_parse_boot_argn("haptic_even", &even, sizeof(even))) {
		even = even < 1 ? 1 : even > 8 ? 8 : even;
	}
	if (PE_parse_boot_argn("haptic_mv", &tap_mv, sizeof(tap_mv))) {
		tap_mv = tap_mv < VIBRATION_MV ? VIBRATION_MV : tap_mv > TAP_MV_MOST ? TAP_MV_MOST : tap_mv;
	}
	if (kernel_thread_start(haptic_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: the motor off, and the module as it was found. */
void
hakios_haptic_pmih_quiesce(void)
{
	bool off;
	unsigned back = 0, wrong = 0;

	if (level < 3 || cfg.write == 0 || leaving) {
		return;
	}
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 100 && __atomic_load_n(&writing, __ATOMIC_SEQ_CST); i++) {
		wait_ms(1);             /* (the thread's write ending: a stopped CPU's never does) */
	}
	off = motor_off();
	for (unsigned i = 0; off && i < WRITABLES; i++) {
		struct writable *w = &writables[i];

		if (w->known && ours(w->p)) {
			*(send(w->p, w->reg, w->was, true) == NULL ? &back : &wrong) += 1;
		}
	}
	say("haptic: at the run's end: %u taps and %u vibrations played (%u cut at %u ms), from %llu frames Darwin wrote; the motor is "
	    "%s, %u registers put back%s\n", taps, loops, capped, HAPTIC_MAX_MS, written_frames, off ? "off" : "NOT SEEN TO BE OFF",
	    back, wrong != 0 ? " (NOT ALL)" : "");
}
