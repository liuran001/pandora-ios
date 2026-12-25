/*
 * The charging of a 17 Pro, controlled (boot-arg charge=N, and while it runs `sysctl kern.hakios.charge=N'). A part of
 * soccp_battery.c, whose thread and link to the charger's processor it uses; the numbers and decisions are charge_policy.h's.
 *
 *   charge=0   nothing is ever written: the charger's processor goes by what it has by itself, some 4 to 5 W
 *   charge=1   the PMIC's own charger told its limits: by the pack's temperature (JEITA), its voltage and the kind of charger, 5 V
 *   charge=2   ... and 9 V asked of a USB PD charger that offers it: up to 14 W
 *   charge=3   ... and from one that can set its voltage (PPS), the charge pump at 2:1: up to charge_ma= mA into the battery (5000;
 *              6000 at most: 3 A through the cable). At 4.44 V and under 1.5 A the PMIC finishes alone
 *   charge_usb=N  what a computer's port may be asked for, mA (1500; the PMIC takes less by itself when the port's voltage sags)
 *
 * USB PD is spoken by the charger's processor, not by us: it is only told which voltage and current to ask for. The numbers of
 * its properties and their sizes are from this phone's own modules (mca_qcom_subpmic_proxy.ko, qcom_adsp_pd_protocol.ko; those of
 * other Xiaomis differ); the order of things when the pump is started, held and stopped is Xiaomi's mca_strategy_quickchg.c.
 *
 * What stops the pump, all by itself: the chip's own guards (battery and port over their voltage, too much current, too little --
 * the cable is out --, its watchdog when this kernel no longer talks to it). What this file stops it for, once a second: a fault it
 * tells of, no current, the pack at 45 degrees or 4.5 V, more current than wanted, a gauge or a link that no longer answers. The pump
 * is always switched off FIRST, then the charger's voltage goes down, then the PMIC gets the port back. After three faults with one
 * charger it is not tried again until that one was pulled out.
 *
 * What was seen and done is kept over a restart, too (charge_record.h): with a charger in the phone no computer can read its log.
 *
 * NOT WATCHED: the heat of the USB connector itself, which Android measures with a sensor of its own (mca_connector_antiburn). For
 * that reason too no more than 3 A go through it.
 */
#ifndef HAKIOS_CHARGE_CONTROL_H
#define HAKIOS_CHARGE_CONTROL_H

#include "charge_policy.h"
#include "sc8585.h"
#include "charge_record.h"

#define MCA_CHARGE_ENABLE       0x2003          /* 1 byte; the others here 4 */
#define MCA_CHARGE_CURRENT      0x2005          /* mA */
#define MCA_END_CURRENT         0x2006
#define MCA_END_VOLTAGE         0x2007          /* mV */
#define MCA_INPUT_SUSPEND       0x201c          /* 1 byte: 1, and the PMIC takes nothing from the port */
#define MCA_CHARGER_TYPE        0x2000c
#define MCA_PDOS                0x21014         /* seven of struct charge_pdo */
#define MCA_ASK_PPS             0x2101a         /* mA / 50, and mV / 20 in the upper half */
#define MCA_ASK_FIXED           0x2101b         /* mV */

#define PUMP_AWAKE_PIN          114             /* cp-nlpm-gpio: low, and the pump sleeps */
#define CHARGE_CABLE_UV         4000000
#define CHARGE_TRIES            3
#define CHARGE_FORGOTTEN_S      5               /* the cable out this long: another charger. (A fault of ours can take the voltage away, too) */

extern int get_system_inshutdown(void);         /* bsd/kern/kern_shutdown.c */

SYSCTL_DECL(_kern_hakios);              /* (the node: battery.c) */
static int charge_mode;
SYSCTL_INT(_kern_hakios, OID_AUTO, charge, CTLFLAG_RW | CTLFLAG_LOCKED, &charge_mode, 0,
    "0: charging not controlled, 1: the PMIC's limits, 2: and 9 V, 3: and the pump");

static struct {
	uint32_t pump_ma, usb_ma;               /* boot-args */
	int now;                                /* the mode the last round went by */
	uint32_t type;
	struct charge_pdo pdo[CHARGE_PDOS];
	struct charge_latch latch;
	struct charge_limits told;
	bool told_all;                          /* ... and it took all of them */
	unsigned rounds;                        /* since they were last said */
	unsigned out_s;                         /* how long there has been no cable */
	unsigned blind;                         /* rounds without the gauge */
	unsigned silent;                        /* rounds a PD charger has offered nothing */
	bool pad;                               /* the power is a wireless pad's */

	bool nine, nine_cooled;                 /* 9 V are the contract; ... given up for the heat, until it is cooler */
	unsigned nine_failed;

	bool running, finished;                 /* the pump */
	unsigned failed, missed, unheard, ending, unsaid, seconds;
	int highest_mv;                         /* the battery's voltage at its highest in this run: a later stage is not left again */
	uint32_t request_mv, request_ma, pump_state;    /* pump_state: 0 not looked for, 1 there, 2 not */
	struct charge_pdo offer;
	int hundredths;
} charge = { .pump_ma = 5000, .usb_ma = 1500, .latch = { .band = -1 } };

/* the mode asked for (the sysctl takes any number) */
static int
charge_wanted(void)
{
	int mode = __atomic_load_n(&charge_mode, __ATOMIC_RELAXED);

	return mode < 0 ? 0 : mode > 3 ? 3 : mode;
}

/* ---- what is said to the charger's processor --------------------------------------------------------------------------- */

static bool
charge_say(uint32_t property, uint32_t value, uint32_t size)
{
	static unsigned refused;
	bool good = mca_write(property, &value, size);

	if (!good && refused++ < 20) {
		charge_log("charge: %#x = %u was %s\n", property, value, soccp.broken ? "not sent: the link is broken" : "refused or not answered");
	}
	return good;
}

static uint32_t
charge_bus_mv(void)
{
	uint32_t uv = 0;

	return mca_read(MCA_BUS_VOLTAGE, &uv) ? uv / 1000 : 0;
}

/* until the port has at least (or, `below', at most) this voltage */
static bool
charge_wait_bus(uint32_t mv, bool below, unsigned ms)
{
	for (unsigned waited = 0; waited <= ms && !soccp.broken; waited += 100) {
		uint32_t uv;

		if (mca_read(MCA_BUS_VOLTAGE, &uv) && (below ? uv / 1000 <= mv : uv / 1000 >= mv)) {
			return true;
		}
		sleep_ms(100);
	}
	return false;
}

/*
 * The limits, as the K90's port writes them: a new end voltage or current with charging off meanwhile, so that the PMIC takes it from
 * any state; and the switch last. Said again every half minute, for its processor may have been started anew.
 */
static void
charge_tell(const struct charge_limits *l)
{
	const struct charge_limits *was = &charge.told;
	bool ends = !charge.told_all || l->vterm_mv != was->vterm_mv || l->iterm_ma != was->iterm_ma;
	bool changed = ends || l->enable != was->enable || l->icl_ma != was->icl_ma || l->ichg_ma != was->ichg_ma, good = true;

	if (!changed && ++charge.rounds < 3) {
		return;
	}
	charge.rounds = 0;
	if (ends) {
		good = charge_say(MCA_CHARGE_ENABLE, 0, 1);
	}
	good = charge_say(MCA_END_VOLTAGE, l->vterm_mv, 4) && good;
	good = charge_say(MCA_END_CURRENT, l->iterm_ma, 4) && good;
	good = charge_say(MCA_INPUT_SUSPEND, 0, 1) && good;
	good = charge_say(MCA_INPUT_LIMIT, l->icl_ma, 4) && good;
	if (l->enable) {
		good = charge_say(MCA_CHARGE_CURRENT, l->ichg_ma, 4) && good;
	}
	good = charge_say(MCA_CHARGE_ENABLE, l->enable, 1) && good;
	if (changed) {
		charge_log("charge: %s, %u mA of the port, %u mA into the battery, to %u mV and %u mA%s\n", l->enable ? "on" : "OFF", l->icl_ma, l->ichg_ma,
		    l->vterm_mv, l->iterm_ma, good ? "" : ": NOT ALL TAKEN");
	}
	charge.told = *l;
	charge.told_all = good;
}

/* ---- the pump ------------------------------------------------------------------------------------------------------------ */

/* it answers, and is what it should be. (Its pin NLPM low, it sleeps: Android holds it high from its start on.) */
static bool
pump_there(void)
{
	if (charge.pump_state == 0) {
		if ((rd(GPIO_CFG(PUMP_AWAKE_PIN)) & CFG_OUTPUT) == 0 || (rd(GPIO_IO(PUMP_AWAKE_PIN)) & 2) == 0) {
			uint32_t egpio = (rd(GPIO_CFG(PUMP_AWAKE_PIN)) & GPIO_EGPIO_PRESENT_BIT) ? GPIO_EGPIO_ENABLE_BIT : 0;

			wr(GPIO_IO(PUMP_AWAKE_PIN), 2);
			wr(GPIO_CFG(PUMP_AWAKE_PIN), PULL_NONE | CFG_DRIVE_MA(2) | CFG_OUTPUT | egpio);
			sleep_ms(20);
		}
		charge.pump_state = sc8585_there(&gauge_bus) ? 1 : 2;
		charge_log("charge: the pump %s\n", charge.pump_state == 1 ? "is an SC8585" : "DOES NOT ANSWER: left out");
	}
	return charge.pump_state == 1;
}

/* its guards set for up to 11 V at the port: before the port gets more than 5, for the gate in front of it is this chip's, too */
static bool
pump_prepare(void)
{
	int stuck;

	if (!pump_there()) {
		return false;
	}
	stuck = sc8585_prepare(&gauge_bus);
	if (stuck != 0) {
		charge_log("charge: the pump does not take its register %#x: not used\n", stuck);
		return false;
	}
	return true;
}

static void
pump_say(const char *when)
{
	struct sc8585_look l;
	uint8_t r[0x17];

	if (sc8585_look(&gauge_bus, &l) && sc8585_read(&gauge_bus, 0, r, sizeof(r))) {
		charge_log("charge: pump %s: asked %u mV; port %d mV, in %d mV %d mA, out %d mV, battery %d mV, %d C; %02x %02x %02x %02x %02x %02x %02x "
		    "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", when, charge.request_mv, l.usb_mv, l.bus_mv, l.bus_ma,
		    l.out_mv, l.battery_mv, l.die_c, r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14],
		    r[15], r[16], r[17], r[18], r[19]);
	} else {
		charge_log("charge: pump %s: it does not answer\n", when);
	}
}

/* one look of it into the record */
static void
pump_keep(const char *when, const struct sc8585_look *l, int ma, int target)
{
	charge_note("%s: asked %u mV %u mA; port %d in %d mV %d mA, out %d battery %d mV %d mA (%d wanted), %d.%d C, die %d C\n", when,
	    charge.request_mv, charge.request_ma, l->usb_mv, l->bus_mv, l->bus_ma, l->out_mv, l->battery_mv, ma, target,
	    charge.hundredths / 100, charge.hundredths / 10 % 10, l->die_c);
}

static bool
pump_ask(int mv, uint32_t ma)
{
	charge.request_mv = (uint32_t)mv;
	charge.request_ma = ma;
	charge.unsaid = 0;
	return charge_say(MCA_ASK_PPS, ma / 50 | (uint32_t)mv / PUMP_STEP_MV << 16, 4);
}

/*
 * The pump off, and the PMIC back in its place. In this order whatever happened before: with the pump on, a lower voltage at the port
 * would be the battery's, pumped backwards.
 */
static void
pump_stop(const char *why, bool fault)
{
	bool off = false;

	pump_say(why);
	for (int tries = 0; tries < 5 && !off; tries++) {
		off = sc8585_set(&gauge_bus, SC8585_CONTROL, SC8585_ON, 0);
	}
	if (!off) {
		charge_log("charge: THE PUMP DOES NOT SAY THAT IT IS OFF: its watchdog has it within 5 s\n");
		sleep_ms(5500);                 /* (nothing is said to it meanwhile) */
	}
	(void)charge_say(MCA_ASK_FIXED, 5000, 4);
	if (!charge_wait_bus(6000, true, 3000)) {
		charge_log("charge: the port is still at %u mV\n", charge_bus_mv());
	}
	if (off) {
		(void)(sc8585_set(&gauge_bus, SC8585_UCP, SC8585_UCP_OFF, 0) && sc8585_set(&gauge_bus, SC8585_TIMERS, 0x07, 0) &&
		    sc8585_set(&gauge_bus, SC8585_ADC_CONTROL, 0x80, 0));
	}
	for (int tries = 0; tries < 3 && !charge_say(MCA_INPUT_SUSPEND, 0, 1) && !soccp.broken; tries++) {
	}
	if (soccp.broken) {
		charge_log("charge: the port cannot be given back to the PMIC over a broken link: IT WILL NOT CHARGE until the phone is started again\n");
	}
	charge.running = charge.nine = false;
	charge.told_all = false;                /* (the PMIC is told everything anew) */
	if (fault) {
		charge.failed++;
	}
	charge_log("charge: the pump is off after %u s: %s%s\n", charge.seconds, why, charge.failed >= CHARGE_TRIES ? "; not tried again with this charger" : "");
}

/* one start of it. False: stopped again, with the reason in the log */
static bool
pump_start(const struct gauge_reading *g)
{
	const struct charge_pdo *offer = charge_pps(charge.pdo, g->mv);
	struct sc8585_look l = { 0 };
	uint32_t bus = charge_bus_mv();
	int want, ask, lost = 0;
	bool good = false;

	if (offer == NULL || !pump_prepare()) {
		charge.failed += offer != NULL;
		return false;
	}
	charge.offer = *offer;
	charge.seconds = charge.missed = charge.unheard = charge.ending = 0;
	charge.highest_mv = 0;
	charge.request_mv = 0;
	sleep_ms(200);                          /* (its measuring has begun) */
	/* first of all: does it measure what others do? Else its numbers are not understood, and nothing is built on them */
	if (!sc8585_look(&gauge_bus, &l) || bus == 0 || l.battery_mv < g->mv - 150 || l.battery_mv > g->mv + 150 ||
	    l.bus_mv < (int)bus - 600 || l.bus_mv > (int)bus + 600) {
		pump_say("measures something else than the gauge and the manager");
		charge_log("charge: the gauge says %d mV, the manager %u mV: the pump is not used\n", g->mv, bus);
		(void)sc8585_set(&gauge_bus, SC8585_ADC_CONTROL, 0x80, 0);
		charge.failed++;
		return false;
	}
	charge_log("charge: the pump is started: %u to %u mV, %u mA offered; the battery %d mV, %d mA\n", offer->min_mv, offer->max_mv, offer->max_ma,
	    g->mv, g->ma);

	/* 1. the port taken from the PMIC, and the voltage brought to a little over twice the battery's */
	if (!charge_say(MCA_INPUT_SUSPEND, 1, 1)) {
		pump_stop("the PMIC keeps the port", true);
		return false;
	}
	want = l.battery_mv * PUMP_RATIO + PUMP_MORE_MV;
	ask = pump_request(want, l.battery_mv, &charge.offer);
	for (int tries = 0; tries < 12 && !good; tries++) {
		if (!pump_ask(ask, 1000)) {
			pump_stop("the charger is not asked", true);
			return false;
		}
		sleep_ms(300);
		if (!sc8585_look(&gauge_bus, &l)) {
			pump_stop("it does not answer", true);
			return false;
		}
		pump_keep("to the voltage", &l, 0, 0);
		good = l.bus_mv >= want - 100 && l.bus_mv <= want + 200;
		if (!good && tries >= 2) {      /* (the first two wait for the charger only) */
			ask = pump_request(ask + (want - l.bus_mv > 200 ? 200 : want - l.bus_mv < -200 ? -200 : want - l.bus_mv),
			    l.battery_mv, &charge.offer);
		}
	}
	if (!good) {
		pump_stop("the charger does not come to the voltage", true);
		return false;
	}

	/* 2. on, without the guard against too little current, for there is none yet; the voltage raised until some flows */
	if (!sc8585_set(&gauge_bus, SC8585_UCP, SC8585_UCP_OFF, SC8585_UCP_OFF) ||
	    !sc8585_set(&gauge_bus, SC8585_TIMERS, 0x3f, SC8585_START_5S | SC8585_WATCHDOG_5S) ||
	    !sc8585_set(&gauge_bus, SC8585_CONTROL, SC8585_ON, SC8585_ON)) {
		pump_stop("it does not go on", true);
		return false;
	}
	good = false;
	for (int tries = 0; tries < 12 && !good; tries++) {
		sleep_ms(300);
		if (!sc8585_look(&gauge_bus, &l)) {
			break;
		}
		pump_keep((l.control & SC8585_ON) ? "on" : "WENT OFF", &l, 0, 0);
		if ((l.control & SC8585_ON) == 0) {
			if (++lost > 3 || !sc8585_set(&gauge_bus, SC8585_CONTROL, SC8585_ON, SC8585_ON)) {
				break;
			}
		} else if (l.bus_ma >= 400) {
			good = true;
			break;
		}
		ask = pump_request(ask + 2 * PUMP_STEP_MV, l.battery_mv, &charge.offer);
		if (!pump_ask(ask, 1000)) {
			break;
		}
	}
	if (!good) {
		pump_stop("no current flows", true);
		return false;
	}

	/* 3. the guard back; from here on it is pump_second()'s */
	if (!sc8585_set(&gauge_bus, SC8585_UCP, SC8585_UCP_OFF, 0)) {
		pump_stop("its guard against no current does not go on", true);
		return false;
	}
	charge.running = true;
	pump_say("runs");
	return true;
}

/* once a second while it runs: is all well, and a step up or down. `answered': the manager still does */
static void
pump_second(bool answered)
{
	struct sc8585_look l = { 0 };
	uint32_t mv = 0, ma16 = 0, kelvin = 0, offered = charge.offer.max_ma, most_bus;
	int ma, target, step, ask;
	bool gauge;

	charge.seconds++;
	/* (its watchdog is fed with a write too, not knowing whether a read is enough for it) */
	(void)sc8585_write(&gauge_bus, SC8585_TIMERS, SC8585_START_5S | SC8585_WATCHDOG_5S);
	if (!sc8585_look(&gauge_bus, &l) && !sc8585_look(&gauge_bus, &l)) {
		pump_stop("it does not answer", true);
		return;
	}
	gauge = gauge_word(&gauge_bus, GAUGE_VOLTAGE, &mv) && gauge_word(&gauge_bus, GAUGE_CURRENT, &ma16) &&
	    gauge_word(&gauge_bus, GAUGE_TEMPERATURE, &kelvin) && mv >= 2500 && mv <= 5000 && kelvin >= 2331 && kelvin <= 3631;
	/* (before the phone starts again: what comes next would find the PMIC without the port) */
	if (soccp.broken || charge_wanted() < 3 || get_system_inshutdown()) {
		pump_stop(soccp.broken ? "the link is broken" : charge_wanted() < 3 ? "switched off" : "the phone goes down", false);
		return;
	}
	if ((l.control & SC8585_ON) == 0) {
		pump_stop("it went off by itself", true);
		return;
	}
	if (l.bus_ma < 150) {
		pump_stop("no current", true);
		return;
	}
	charge.missed = gauge && answered ? 0 : charge.missed + 1;
	if (charge.missed >= 3) {
		pump_stop(gauge ? "the manager does not answer" : "the gauge does not answer", true);
		return;
	}
	if (l.battery_mv > PUMP_STOP_MV + 50 || l.die_c > 100 || l.bus_ma > PUMP_MOST_MA / PUMP_RATIO + 500) {
		pump_stop("over a limit", true);
		return;
	}
	if (!gauge) {
		return;                         /* (nothing is changed on half a look) */
	}
	ma = (int16_t)ma16;
	charge.hundredths = (int)kelvin * 10 - 27315;
	if (charge.hundredths >= PUMP_STOP_C100_MOST || charge.hundredths < PUMP_STOP_C100_LEAST) {
		pump_stop("the pack is too warm or too cold", false);
		return;
	}
	mv = l.battery_mv > (int)mv ? (uint32_t)l.battery_mv : mv;
	charge.highest_mv = (int)mv > charge.highest_mv ? (int)mv : charge.highest_mv;
	target = pump_target(charge.hundredths, charge.highest_mv, (int)charge.pump_ma);
	if (charge.seconds <= 60 || charge.seconds % 5 == 0) {
		pump_keep("pump", &l, ma, target);
	}
	if (mv > PUMP_STOP_MV || ma > PUMP_MOST_MA + 500) {
		pump_stop("over a limit", true);
		return;
	}
	charge.ending = mv >= PUMP_END_MV - 25 && ma < PUMP_END_MA ? charge.ending + 1 : 0;
	if (charge.ending >= 5) {
		charge.finished = true;
		pump_stop("the rest is the PMIC's", false);
		return;
	}
	most_bus = (uint32_t)pump_bus_most(target, offered);
	step = pump_step((int)mv, ma, l.bus_ma, target, (int)most_bus);
	ask = pump_request((int)charge.request_mv + step, (int)mv, &charge.offer);
	/* (asked again every 5 s even when nothing changes: a charger that hears nothing for 10 falls back to 5 V) */
	if (ask != (int)charge.request_mv || ++charge.unsaid >= 5 || charge.request_ma < most_bus) {
		charge.unheard = pump_ask(ask, most_bus + 200 < offered ? most_bus + 200 : offered) ? 0 : charge.unheard + 1;
		if (charge.unheard >= 3) {
			pump_stop("the charger is not asked", true);
			return;
		}
	}
	if (charge.seconds % 60 == 5) {
		pump_say("at work");
		charge_log("charge: the battery %u mV, %d mA of %d wanted, %d.%d C\n", mv, ma, target, charge.hundredths / 100,
		    charge.hundredths / 10 % 10);
	}
}

/* ---- the rounds ------------------------------------------------------------------------------------------------------------ */

/* 9 V when they are offered, 5 when not or when they are not good any more */
static void
charge_volts(const struct gauge_reading *g, uint32_t bus_mv)
{
	uint32_t offered = charge_fixed(charge.pdo, 9000);

	if (g->temperature_hundredths >= 4500) {
		charge.nine_cooled = true;
	} else if (g->temperature_hundredths < 4200) {
		charge.nine_cooled = false;
	}
	if (charge.nine && bus_mv < 8000) {
		charge_log("charge: the 9 V are gone (%u mV)\n", bus_mv);
		charge.nine = false;
		charge.nine_failed++;
	}
	if (charge.now >= 2 && offered >= 1000 && g->percent < 97 && !charge.nine_cooled && charge.nine_failed < CHARGE_TRIES) {
		if (!charge.nine) {
			(void)pump_prepare();
			charge.nine = charge_say(MCA_ASK_FIXED, 9000, 4) && charge_wait_bus(8000, false, 3000);
			if (charge.nine) {
				charge_log("charge: 9 V, %u mA offered\n", offered);
			} else {
				charge.nine_failed++;
				charge_log("charge: no 9 V came (%u mV): 5 V\n", charge_bus_mv());
				(void)charge_say(MCA_ASK_FIXED, 5000, 4);
			}
		}
	} else if (charge.nine) {
		charge.nine = false;
		(void)charge_say(MCA_ASK_FIXED, 5000, 4);
		(void)charge_wait_bus(6000, true, 3000);
	}
}

static void
charge_look_at_the_charger(void)
{
	uint32_t type = 0;
	struct charge_pdo pdo[CHARGE_PDOS] = { { 0 } };

	if (!mca_read(MCA_CHARGER_TYPE, &type)) {
		return;
	}
	if (charger_is_pd(type) && !mca_read_all(MCA_PDOS, pdo, sizeof(pdo))) {
		return;
	}
	if (type != charge.type || memcmp(pdo, charge.pdo, sizeof(pdo)) != 0) {
		charge_log("charge: a charger of type %u\n", type);
		for (int i = 0; i < CHARGE_PDOS; i++) {
			if (pdo[i].max_mv != 0) {
				charge_log("charge:   offers %u to %u mV, %u mA (%#x)%s\n", pdo[i].min_mv, pdo[i].max_mv, pdo[i].max_ma, pdo[i].more,
				    charge_pdo_good(&pdo[i]) ? "" : ": NOT BELIEVED");
			}
		}
	}
	if (type != CHARGER_UNKNOWN && charge.type == CHARGER_UNKNOWN) {
		/* (it may be the PC, a USB-C port of which is a PD charger, too: if its cable carries the log again, the record is in it) */
		__atomic_store_n(&charge_kept.aloud, true, __ATOMIC_RELEASE);
	}
	charge.type = type;
	memcpy(charge.pdo, pdo, sizeof(pdo));
}

/* the control given up: the pump off, and what is safe without a look at the battery */
static void
charge_leave(const char *why)
{
	const struct charge_limits low = { true, 500, 500, 4450, 333 };

	if (charge.running) {
		pump_stop(why, false);
	}
	if (charge.now > 0 && !soccp.broken) {
		if (charge.nine) {
			charge.nine = false;
			(void)charge_say(MCA_ASK_FIXED, 5000, 4);
		}
		charge_log("charge: no more control (%s): low limits\n", why);
		charge.told_all = false;
		charge_tell(&low);
		charge.told_all = false;
	}
	charge.now = 0;
}

/* every 10 s, and at once when the cable comes or goes. `g': the gauge's reading, NULL without one */
static void
charge_round(const struct gauge_reading *g, bool manager, uint32_t bus_uv)
{
	struct charge_limits l;
	uint32_t source = 0;

	if (charge_wanted() == 0) {
		charge_leave("switched off");
		return;
	}
	charge.now = charge_wanted();
	if (charge.running || !manager || get_system_inshutdown()) {
		return;                         /* (the seconds have it; or: nobody to tell; or: nothing new is begun) */
	}
	if (bus_uv <= CHARGE_CABLE_UV) {
		if (charge.type != CHARGER_UNKNOWN) {
			charge_note("the cable is out\n");
		}
		charge.nine = charge.pad = false;
		charge.silent = 0;
		charge.type = CHARGER_UNKNOWN;
		memset(charge.pdo, 0, sizeof(charge.pdo));
		charge.told_all = false;
		return;
	}
	charge_look_at_the_charger();
	if (charge_from_a_pad(charge.type, bus_uv / 1000, charge.nine)) {
		if (!charge.pad) {
			charge_log("charge: %u mV and no charger's type: a wireless pad, left to the charge manager\n", bus_uv / 1000);
		}
		charge.pad = true;
		charge.told_all = false;
		return;
	}
	charge.pad = false;
	charge.silent = charger_is_pd(charge.type) && !charge_offers_any(charge.pdo) ? charge.silent + 1 : 0;
	if (charge.silent == CHARGE_SILENT_ROUNDS) {
		charge_log("charge: a PD charger that offers nothing: taken for a quick charger at 5 V\n");
	}
	charge.blind = g == NULL ? charge.blind + 1 : 0;
	if (g == NULL) {
		if (charge.blind >= 3) {        /* a battery nobody looks at: hardly anything goes into it */
			l = (struct charge_limits){ true, 500, 300, 4400, 333 };
			charge_tell(&l);
		}
		return;
	}
	if (charge.now >= 3 && !charge.finished && charge.failed < CHARGE_TRIES && charge_pps(charge.pdo, g->mv) != NULL &&
	    pump_may_start(g->percent, g->mv, g->temperature_hundredths) && pump_start(g)) {
		return;
	}
	charge_volts(g, charge_bus_mv());
	if (charger_is_pd(charge.type)) {
		source = charge_fixed(charge.pdo, charge.nine ? 9000 : 5000);
	}
	charge_limits_for(g->temperature_hundredths, g->mv, charge_type_for(charge.type, charge_offers_any(charge.pdo), charge.silent), source,
	    charge.usb_ma, &charge.latch, &l);
	charge_tell(&l);
	if (charge.type != CHARGER_SDP) {
		uint32_t now_uv = 0, now_ua = 0;

		(void)(mca_read(MCA_BUS_VOLTAGE, &now_uv) && mca_read(MCA_BUS_CURRENT, &now_ua));
		charge_note("PMIC: port %u mV %u mA; battery %d mV %d mA, %u %%, %d.%d C\n", now_uv / 1000, now_ua / 1000, g->mv, g->ma,
		    (unsigned)g->percent, g->temperature_hundredths / 100, g->temperature_hundredths / 10 % 10);
	}
}

/* every second between the rounds; true: a round is wanted now */
static bool
charge_second(bool answered, uint32_t bus_uv)
{
	bool was = charge.running;

	if (was) {
		pump_second(answered);
	}
	if (answered && !was) {
		charge.out_s = bus_uv > CHARGE_CABLE_UV ? 0 : charge.out_s + 1;
		if (charge.out_s == CHARGE_FORGOTTEN_S) {
			charge.failed = charge.nine_failed = 0;
			charge.finished = false;
		}
	}
	return (was && !charge.running) || (charge.now != charge_wanted() && !charge.running);
}

static void
charge_init(void)
{
	uint32_t mode = 0;

	PE_parse_boot_argn("charge", &mode, sizeof(mode));
	PE_parse_boot_argn("charge_ma", &charge.pump_ma, sizeof(charge.pump_ma));
	PE_parse_boot_argn("charge_usb", &charge.usb_ma, sizeof(charge.usb_ma));
	charge.pump_ma = charge.pump_ma < 2000 ? 2000 : charge.pump_ma > PUMP_MOST_MA ? PUMP_MOST_MA : charge.pump_ma;
	charge.usb_ma = charge.usb_ma < 100 ? 100 : charge.usb_ma > 2500 ? 2500 : charge.usb_ma;
	charge_mode = mode > 3 ? 3 : (int)mode;
	if (mode != 0) {
		charge_record_init();
	}
}

#endif /* HAKIOS_CHARGE_CONTROL_H */
