/*
 * A 17 Pro charged (drivers/board/charge_control.h in soccp_battery.c) against a model of all it has to do with: the charger's
 * processor (soccp_battery_test.c's), which asks a USB PD charger for its voltages; a cable with a resistance; the SC8585 pump on the
 * gauge's bus, with its guards and its watchdog; and a battery. What is checked: what flows, what never does, and the order things are
 * done in when something goes wrong.
 *
 *   charge_control_test SCENARIO      one scenario a process
 *
 * Time is what the driver has waited: a second of its waits takes a hundredth of one here, and the pump's watchdog and the test go by
 * the same clock, however busy the computer is.
 */
#define CHARGE_CONTROL_TEST
#define FASTER 100
#include "soccp_battery_test.c"

#include <time.h>

static volatile uint64_t passed;                /* ns the driver has waited */

static void
waits(uint32_t interval, uint32_t scale)
{
	uint64_t ns = (uint64_t)interval * scale;
	struct timespec t = { (time_t)(ns / FASTER / 1000000000ull), (long)(ns / FASTER % 1000000000ull) };

	nanosleep(&t, NULL);
	passed += ns;
}

static struct {
	/* the charger and the port */
	bool plugged, deaf_9v, deaf_pps, refuses_suspend, mute, closes, deaf_later;
	uint32_t type;
	struct charge_pdo pdo[7];
	volatile double contract_mv;
	/* the PMIC, as it was told */
	volatile uint32_t suspend, icl, ichg, vterm, iterm, enable;
	volatile unsigned writes, fixed_asked, pps_asked, enables_off;
	/* the battery */
	volatile double ocv, load;
	double grows;                   /* mV of the cell's voltage for each look at the bus and each ampere */
	/* what came of it */
	volatile double ibus, ibat, vbat, vbus;
	volatile double most_ibus, most_ibat, most_vbat;
	/* the pump */
	double fed;                     /* when it was last spoken to */
	bool trips, lies;               /* it goes off by itself; its measuring says something else */
	volatile unsigned starts, trips_seen, order_wrong, barked;
	unsigned device_starts;
} world = { .ocv = 3900, .load = 500, .fed = 0, .type = CHARGER_PPS };

static double
seconds(void)
{
	return (double)passed / 1e9;
}

static void
word(uint8_t *at, double value)
{
	int v = value < 0 ? 0 : (int)(value + .5);

	at[0] = (uint8_t)(v >> 8);
	at[1] = (uint8_t)v;
}

/* its watchdog, whoever looks */
static void
the_watchdog(void)
{
	if ((device.reg_b[0x0b] & 0x80) && (device.reg_b[0x0d] & 7) == 4 && seconds() - world.fed > 5) {
		device.reg_b[0x0b] &= 0x7f;
		world.barked++;
	}
}

/* (in the driver's thread, at the beginning of a transfer: what is read in one is of one moment) */
static void
the_power(void)
{
	uint8_t *r = device.reg_b;
	bool on;
	double v = world.plugged ? world.contract_mv : 0, ibus = 0, ibat = -world.load;

	if (device.starts == world.device_starts) {
		return;
	}
	world.device_starts = device.starts;
	if (device.address_b == 0) {
		/* the bus to it is dead; it goes on by itself */
	} else if (device.bank == device.reg_b) {
		world.fed = seconds();
	}
	the_watchdog();
	on = r[0x0b] & 0x80;
	if (on && world.trips && ++world.trips_seen % 40 == 0) {
		r[0x0b] &= 0x7f;
		on = false;
	}
	if (on) {
		ibus = (v - 2 * world.ocv + 2 * world.load * .03) / (.150 + 4 * .03 + 4 * .01);
		ibus = ibus < 0 ? 0 : ibus;
		if ((r[0x07] & 0x80) == 0 && ibus < 100) {      /* its guard against no current */
			r[0x0b] &= 0x7f;
			on = false;
			ibus = 0;
		}
		ibat = 2 * ibus - world.load;
	} else if (v > 4000 && !world.suspend) {
		ibus = world.icl;
		ibat = world.enable ? ibus * v / 4000 * .9 - world.load : 0;
		ibat = ibat > world.ichg ? world.ichg : ibat;
		ibat = world.ocv >= world.vterm ? 0 : ibat;
	}
	world.ocv += world.grows * ibat / 1000;
	world.ibus = ibus;
	world.ibat = ibat;
	world.vbat = world.ocv + ibat * .03;
	world.vbus = v > 0 ? v - ibus * .150 : on ? 2 * world.vbat : 0;
	world.most_ibus = ibus > world.most_ibus ? ibus : world.most_ibus;
	world.most_ibat = ibat > world.most_ibat ? ibat : world.most_ibat;
	world.most_vbat = world.vbat > world.most_vbat ? world.vbat : world.most_vbat;
	word(&r[0x17], world.ibus * 1000 / 1875);
	word(&r[0x19], world.vbus * (world.lies ? 50 : 100) / 625);
	word(&r[0x1b], world.vbus * 100 / 625);
	word(&r[0x1f], world.vbat * 100 / 125);
	word(&r[0x21], world.vbat * 100 / 125);
	word(&r[0x27], 2 * 45);
	r[0x0a] = on ? 2 : 0;
	device.reg[0x08] = (uint8_t)(int)world.vbat;
	device.reg[0x09] = (uint8_t)((int)world.vbat >> 8);
	device.reg[0x0c] = (uint8_t)(int16_t)ibat;
	device.reg[0x0d] = (uint8_t)((int16_t)ibat >> 8);
}

static void
written(uint8_t reg, uint8_t value)
{
	if (device.bank == device.reg_b && reg == 0x0b && (value & 0x80) && !(device.reg_b[0x0b] & 0x80)) {
		world.starts++;
		/* the port must be the pump's alone, its guards set, its watchdog on, the voltage right */
		if (!world.suspend || device.reg_b[0x01] != 6 || device.reg_b[0x05] != 0x2d || device.reg_b[0x06] != 13 || device.reg_b[0x0e] != 1 ||
		    (device.reg_b[0x0d] & 7) != 4 || world.contract_mv < 2 * world.vbat || world.contract_mv > 2 * world.vbat + 1000) {
			world.order_wrong++;
		}
	}
	device.bank[reg] = value;
}

static bool
the_manager(uint32_t opcode, uint32_t property, const uint8_t *data, uint32_t *result, uint8_t *answer)
{
	uint32_t v = 0;

	if (world.mute) {
		return false;
	}
	if (world.closes) {
		world.mute = true;
		says(GLINK_CLOSE, 7, 0, NULL, 0);
		return false;
	}
	the_watchdog();
	if (opcode == 1) {
		switch (property) {
		case 0x20002: v = (uint32_t)(world.plugged ? world.contract_mv - world.ibus * .15 : device.reg_b[0x0b] & 0x80 ? 2 * world.vbat : 0) * 1000; break;
		case 0x20004: v = (uint32_t)world.ibus * 1000; break;
		case 0x20001: v = world.plugged; break;
		case 0x2000c: v = world.plugged ? world.type : 0; break;
		case 0x2001: v = 3; break;
		case 0x21014: memcpy(answer, world.pdo, sizeof(world.pdo)); return true;
		default: v = 7; break;
		}
		memcpy(answer, &v, 4);
		return true;
	}
	if (opcode != 2) {
		wrong++;
		return true;
	}
	memcpy(&v, data, 4);
	world.writes++;
	switch (property) {
	case 0x2003: world.enable = data[0]; world.enables_off += data[0] == 0; break;
	case 0x2005: world.ichg = v; break;
	case 0x2006: world.iterm = v; break;
	case 0x2007: world.vterm = v; break;
	case 0x2008: world.icl = v; break;
	case 0x201c:
		if (world.refuses_suspend && data[0]) {
			*result = 5;
			break;
		}
		world.suspend = data[0];
		world.order_wrong += !data[0] && (device.reg_b[0x0b] & 0x80);           /* two at one port */
		break;
	case 0x2101b:
		world.fixed_asked++;
		world.order_wrong += (device.reg_b[0x0b] & 0x80) != 0;          /* the voltage taken from a pump that runs */
		if (v == 5000 || !world.deaf_9v) {
			world.contract_mv = v;
		}
		break;
	case 0x2101a:
		world.pps_asked++;
		if (world.deaf_later) {
			*result = 3;
			break;
		}
		if (!world.deaf_pps) {
			world.contract_mv = (v >> 16) * 20;
		}
		break;
	default: wrong++; break;
	}
	return true;
}

static void
temperature(int celsius)
{
	int kelvin10 = celsius * 10 + 2732;

	device.reg[0x06] = (uint8_t)kelvin10;
	device.reg[0x07] = (uint8_t)(kelvin10 >> 8);
}

static void
plug(uint32_t type, unsigned offers)
{
	static const struct charge_pdo all[4] = { { 5000, 5000, 3000, 0 }, { 9000, 9000, 2220, 0 }, { 3300, 5900, 3000, 1 }, { 3300, 11000, 3000, 1 } };

	memset(world.pdo, 0, sizeof(world.pdo));
	memcpy(world.pdo, all, offers * sizeof(all[0]));
	world.type = type;
	world.contract_mv = 5000;
	world.plugged = true;
}

static void
begin(const char *arguments)
{
	xiaomi = true;
	manager = the_manager;
	device.address_b = 0x6e;
	device.reg_b[0x6e] = 0x85;
	device.reg_b[0x0b] = 0x38;
	device.written = written;
	world.enable = 1;
	world.icl = 1000;
	world.ichg = 1000;
	world.vterm = 4400;
	phone(arguments);
	temperature(28);
	hakios_soccp_battery_init();
}

#define ON      (device.reg_b[0x0b] & 0x80)
/* (and a minute of ours at most, should it wait no more) */
#define UNTIL(cond, s) do { double end = seconds() + (s); \
	for (unsigned waited = 0; !(cond) && seconds() < end && waited < 300000; waited++) usleep(200); } while (0)
/* (the_power() works with what the driver looks at: a round or two after a change) */
#define PASS(s) UNTIL(false, s)

static void
in_order_always(void)
{
	CHECK(world.order_wrong == 0 && wrong == 0 && not_questions == 0, "in order: %u, %u wrong, %s", world.order_wrong, wrong, log_text);
	CHECK((device.reg_b[0x0b] & 0x38) == 0x38, "the gates in front of the port untouched: %#x", device.reg_b[0x0b]);
	CHECK(device.driven_high == 0, "no line driven high");
}

static void
not_asked_for(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1");
	PASS(60);
	CHECK(reports > 0 && world.writes == 0 && device.writes == 0 && !logged("charge:"), "%u writes, %u to the chips: %s", world.writes, device.writes,
	    log_text);
}

static void
the_limits(void)
{
	plug(CHARGER_DCP, 0);
	begin("soccp=2 gauge=1 charge=1");
	UNTIL(world.icl == 1600 && world.enable && world.ichg == 2000, 30);
	PASS(1);
	CHECK(world.icl == 1600 && world.ichg == 2000 && world.vterm == 4470 && world.iterm == 333 && world.enable == 1 && world.suspend == 0,
	    "%u %u %u %u: %s", world.icl, world.ichg, world.vterm, world.iterm, log_text);
	temperature(5);
	UNTIL(world.ichg == 728, 40);
	CHECK(world.ichg == 728 && world.vterm == 4490, "in the cold: %u", world.ichg);
	temperature(-15);
	UNTIL(world.enable == 0 && world.vterm == 4480, 40);
	PASS(2);
	CHECK(world.enable == 0 && world.suspend == 0, "frozen: not at all, and the phone runs from the port");
	temperature(60);
	PASS(30);
	CHECK(world.enable == 0, "hot: not at all");
	temperature(28);
	UNTIL(world.enable == 1, 40);
	CHECK(world.enable == 1, "again: %s", log_text);
	CHECK(world.fixed_asked == 0 && world.pps_asked == 0 && device.writes == 0, "nothing else touched");
	in_order_always();
}

/* a quick charger with a USB-A socket: said to be a PD one, and nothing is offered */
static void
an_old_quick_charger(void)
{
	plug(CHARGER_PD, 0);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.icl == 500, 30);
	CHECK(world.icl == 500, "its offers may still come: %u", world.icl);
	UNTIL(world.icl == 1200, 60);
	PASS(1);
	CHECK(world.icl == 1200 && world.ichg == 2000 && world.enable == 1, "%u %u: %s", world.icl, world.ichg, log_text);
	PASS(60);
	CHECK(world.fixed_asked == 0 && world.pps_asked == 0 && world.starts == 0 && world.icl == 1200, "never asked for a voltage it has not offered");
	plug(CHARGER_PD, 1);
	UNTIL(world.icl == 1600, 40);
	CHECK(world.icl == 1600, "offers that come late count: %u", world.icl);
	in_order_always();
}

/* a wireless pad: power without a charger's type */
static void
a_pad(void)
{
	plug(CHARGER_UNKNOWN, 0);
	world.contract_mv = 10980;
	begin("soccp=2 gauge=1 charge=3");
	PASS(60);
	CHECK(world.writes == 0 && world.starts == 0 && logged("a wireless pad"), "%u writes: %s", world.writes, log_text);
	world.plugged = false;
	UNTIL(logged("the cable is out"), 15);
	plug(CHARGER_DCP, 0);
	UNTIL(world.icl == 1600 && world.ichg == 2000, 40);
	CHECK(world.icl == 1600 && world.ichg == 2000, "a cable after it: %u %u", world.icl, world.ichg);
	in_order_always();
}

static void
nine_volts(void)
{
	plug(CHARGER_PD, 2);
	begin("soccp=2 gauge=1 charge=2");
	UNTIL(world.contract_mv == 9000 && world.icl == 1600 && world.enable, 40);
	PASS(1);
	CHECK(world.contract_mv == 9000 && world.icl == 1600 && world.ichg == 3000 && world.enable == 1, "%f %u %u: %s", world.contract_mv, world.icl,
	    world.ichg, log_text);
	PASS(40);
	CHECK(world.fixed_asked == 1 && world.pps_asked == 0 && world.starts == 0, "asked once: %u", world.fixed_asked);
	temperature(46);
	UNTIL(world.contract_mv == 5000, 40);
	CHECK(world.contract_mv == 5000, "warm: 5 V again");
	temperature(43);
	PASS(30);
	CHECK(world.contract_mv == 5000, "still");
	temperature(40);
	UNTIL(world.contract_mv == 9000, 40);
	CHECK(world.contract_mv == 9000, "cooler: 9 V");
	in_order_always();
}

static void
nine_volts_that_do_not_come(void)
{
	world.deaf_9v = true;
	plug(CHARGER_PD, 2);
	begin("soccp=2 gauge=1 charge=2");
	PASS(120);
	CHECK(world.fixed_asked == 6 && logged("no 9 V came"), "three times, and 5 V after each: %u: %s", world.fixed_asked, log_text);
	CHECK(world.icl == 1600 && world.enable == 1, "charged with 5 V: %u", world.icl);
	in_order_always();
}

static void
the_pump(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4600, 90);
	PASS(60);
	CHECK(world.ibat > 4600 && world.ibat < 5200 && ON && world.suspend == 1, "%.0f mA into the battery: %s", world.ibat, log_text);
	CHECK(world.most_ibat < 5600 && world.most_ibus < 3000 && world.starts == 1, "at most %.0f and %.0f, %u starts", world.most_ibat, world.most_ibus,
	    world.starts);
	CHECK((device.reg_b[0x07] & 0x80) == 0, "its guard against no current is on");
	UNTIL(last.current_ua > 4500000, 30);
	CHECK(last.external == 1 && last.status == 1 && last.current_ua > 4500000, "iOS is told: %d %d %d", last.external, last.status, last.current_ua);
	world.plugged = false;
	UNTIL(!ON && !world.suspend, 20);
	CHECK(!ON && world.suspend == 0, "out: off, and the PMIC has the port: %s", log_text);
	PASS(20);
	CHECK(last.external == 0, "iOS is told");
	plug(CHARGER_PPS, 4);
	UNTIL(world.ibat > 4600, 90);
	CHECK(world.ibat > 4600 && world.starts == 2, "in again: %u: %s", world.starts, log_text);
	in_order_always();
}

static void
no_more_than_allowed(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3 charge_ma=20000");
	UNTIL(world.ibat > 4800, 90);
	PASS(60);
	CHECK(world.ibat > 4800 && world.most_ibat < 6200 && world.most_ibus < 3200, "%.0f, at most %.0f and %.0f: %s", world.ibat, world.most_ibat,
	    world.most_ibus, log_text);
	in_order_always();
}

/* to the end: the voltage held, the current falls, the PMIC goes on alone */
static void
to_the_end(void)
{
	world.ocv = 4320;
	world.grows = .02;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(ON, 30);
	UNTIL(!ON && !world.suspend, 400);
	CHECK(logged("the rest is the PMIC's") && !ON && world.suspend == 0, "%s", log_text);
	CHECK(world.most_vbat < 4475, "the battery at most at %.0f mV", world.most_vbat);
	UNTIL(world.contract_mv == 9000 && world.enable && world.vterm == 4470, 60);
	CHECK(world.contract_mv == 9000 && world.enable == 1 && world.vterm == 4470, "with 9 V: %f", world.contract_mv);
	PASS(60);
	CHECK(world.starts == 1, "and the pump stays off: %u", world.starts);
	in_order_always();
}

static void
too_warm(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4600, 90);
	temperature(41);
	UNTIL(world.ibat < 3200, 40);
	CHECK(world.ibat < 3200 && ON, "warm: slower: %.0f", world.ibat);
	temperature(46);
	UNTIL(!ON && !world.suspend, 20);
	CHECK(!ON && world.suspend == 0 && logged("too warm"), "off: %s", log_text);
	PASS(30);
	CHECK(!ON && world.contract_mv == 5000, "and stays off: %f", world.contract_mv);
	temperature(35);
	UNTIL(world.ibat > 4600, 120);
	CHECK(world.ibat > 4600 && world.starts == 2, "cool: again: %.0f, %u", world.ibat, world.starts);
	in_order_always();
}

/* it goes off by itself: three times, then no more with this charger */
static void
faults(void)
{
	world.trips = true;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(charge.failed >= 3, 300);
	PASS(60);
	CHECK(charge.failed == 3 && !ON && world.suspend == 0, "%u: %s", charge.failed, log_text);
	CHECK(world.contract_mv == 9000 && world.enable == 1 && world.icl == 1600, "charged with 9 V instead: %f", world.contract_mv);
	world.plugged = false;
	PASS(20);
	CHECK(charge.failed == 0, "another charger is another matter");
	in_order_always();
}

static void
no_voltage(void)
{
	world.deaf_pps = true;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(charge.failed >= 3 && world.contract_mv == 9000, 200);
	CHECK(world.starts == 0 && charge.failed == 3 && logged("does not come to the voltage") && world.suspend == 0, "%s", log_text);
	CHECK(world.contract_mv == 9000, "9 V instead");
	in_order_always();
}

static void
not_what_it_seems(void)
{
	world.lies = true;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	PASS(80);
	CHECK(world.starts == 0 && world.pps_asked == 0 && logged("measures something else"), "%s", log_text);
	in_order_always();
}

static void
no_pump(void)
{
	device.absent = false;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	device.address_b = 0;
	UNTIL(world.contract_mv == 9000, 60);
	CHECK(logged("DOES NOT ANSWER") && world.contract_mv == 9000 && world.pps_asked == 0, "%s", log_text);
}

static void
the_pmic_keeps_the_port(void)
{
	world.refuses_suspend = true;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	PASS(80);
	CHECK(world.starts == 0 && charge.failed == 3 && logged("keeps the port"), "%s", log_text);
	in_order_always();
}

/* its bus dies while it runs: the watchdog has it, and only then is the voltage lowered */
static void
the_pump_is_lost(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4000, 90);
	device.address_b = 0;
	UNTIL(!ON && !world.suspend, 60);
	CHECK(!ON && world.barked == 1 && world.suspend == 0 && logged("DOES NOT SAY THAT IT IS OFF"), "%u: %s", world.barked, log_text);
	in_order_always();
}

static void
the_manager_is_lost(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4000, 90);
	world.mute = true;
	UNTIL(!ON, 60);
	CHECK(!ON, "off: %s", log_text);
	in_order_always();
}

/* 20 degrees: at 4.145 V a slower stage begins, and is not left when the voltage falls with the current */
static void
in_the_cool(void)
{
	double least = 10000;

	world.ocv = 4040;
	world.grows = .003;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	temperature(20);
	UNTIL(world.ibat > 3500, 90);
	CHECK(world.ibat > 3500, "%.0f mA: %s", world.ibat, log_text);
	UNTIL(world.ibat < 2700, 300);
	PASS(5);
	for (int s = 0; s < 80; s++) {
		PASS(1);
		CHECK(world.ibat < 2900, "slow, and slow it stays: %.0f", world.ibat);
		least = world.ibat < least ? world.ibat : least;
	}
	CHECK(least > 1500 && ON && charge.failed == 0, "%.0f: %s", least, log_text);
	in_order_always();
}

static void
no_more_asked(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4000, 90);
	world.deaf_later = true;
	UNTIL(!ON && !world.suspend, 60);
	CHECK(!ON && world.suspend == 0 && logged("the charger is not asked"), "%s", log_text);
	in_order_always();
}

static void
the_link_is_closed(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4000, 90);
	world.closes = true;
	UNTIL(!ON, 60);
	UNTIL(logged("over a broken link"), 60);
	CHECK(!ON && logged("over a broken link") && world.barked == 0, "off by our hand, and said what that means: %s", log_text);
	in_order_always();
}

/* the gauge tells nonsense while it runs */
static void
the_gauge_is_lost(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4000, 90);
	device.reg[0x07] = 0xff;                /* 65535 tenths of a kelvin */
	UNTIL(!ON && !world.suspend, 30);
	CHECK(!ON && world.suspend == 0 && logged("the gauge does not answer"), "off: %s", log_text);
	UNTIL(world.ichg == 300, 120);
	CHECK(world.icl == 500 && world.ichg == 300, "hardly anything into a battery nobody looks at: %u %u: %s", world.icl, world.ichg, log_text);
	in_order_always();
}

static void
the_phone_goes_down(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4000, 90);
	going_down = 1;
	UNTIL(!ON && !world.suspend, 20);
	PASS(30);
	CHECK(!ON && world.suspend == 0 && world.contract_mv == 5000 && world.starts == 1, "left as it was found: %s", log_text);
	in_order_always();
}

static void
switched(void)
{
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=0");
	PASS(30);
	CHECK(world.writes == 0, "nothing at first");
	set_as_root("charge", 3);
	UNTIL(world.ibat > 4000, 90);
	CHECK(world.ibat > 4000, "the pump: %s", log_text);
	set_as_root("charge", 1);
	UNTIL(!ON && !world.suspend, 20);
	PASS(20);
	CHECK(!ON && world.suspend == 0 && world.contract_mv == 5000 && world.icl == 1600, "5 V: %f %u", world.contract_mv, world.icl);
	set_as_root("charge", 0);
	UNTIL(world.icl == 500 && world.ichg == 500 && world.enable, 30);
	PASS(3);
	CHECK(world.icl == 500 && world.ichg == 500 && world.enable == 1, "left with low limits: %u %u: %s", world.icl, world.ichg, log_text);
	{
		unsigned before = world.writes;

		PASS(60);
		CHECK(world.writes == before, "and no more said: %u", world.writes - before);
	}
	in_order_always();
}

static bool
recorded(const char *text)
{
	return memmem(record_file.text, record_file.size, text, strlen(text)) != NULL;
}

/* a run with a charger, kept; and said again when the computer is back */
static void
the_record(void)
{
	static const char before[] = "12.0 ==== the phone is started\n99.9 the pump is off after 7 s: no current\nand half a line";

	memcpy(record_file.text, before, sizeof(before) - 1);
	record_file.size = sizeof(before) - 1;
	begin("soccp=2 gauge=1 charge=3");
	PASS(30);
	CHECK(record_file.writes == 0 && !logged("charge-was: "), "not before the storage is there");
	record_file.there = true;
	UNTIL(logged("charge-was: and half a line"), 60);
	CHECK(logged("charge-was: 99.9 the pump is off after 7 s: no current\n") && logged("charge-was: and half a line\n"), "%s", log_text);
	plug(CHARGER_PPS, 4);
	UNTIL(world.ibat > 4600, 90);
	UNTIL(recorded("5000 wanted"), 60);
	CHECK(memcmp(record_file.text, before, sizeof(before) - 1) == 0, "what was there is still there");
	CHECK(recorded("offers 3300 to 11000 mV, 3000 mA") && recorded("to the voltage: asked") && recorded(" on: asked") && recorded("pump: asked") &&
	    recorded("5000 wanted"), "%.*s", (int)record_file.size, record_file.text);
	CHECK(!logged("pump: asked"), "a line every second is not for the log");
	world.plugged = false;
	UNTIL(!ON, 30);
	UNTIL(recorded("the cable is out"), 60);
	CHECK(recorded("the pump is off after") && recorded("the cable is out"), "%.*s", (int)record_file.size, record_file.text);
	PASS(20);
	plug(CHARGER_SDP, 0);
	UNTIL(logged("a charger of type 1\n") && logged("the cable is out"), 90);
	PASS(20);
	CHECK(logged("charge-now: ") && logged("pump: asked") && logged("the cable is out"), "said to the computer: %s", log_text);
	CHECK(record_file.opened == record_file.closed && record_file.elsewhere == 0, "%u opened, %u closed", record_file.opened, record_file.closed);
	in_order_always();
}

/* the storage refuses, or is not there: the charging goes on, and what was not written is written later */
static void
no_record(void)
{
	record_file.there = record_file.on_the_root = true;
	plug(CHARGER_PPS, 4);
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(world.ibat > 4600, 90);
	PASS(20);
	CHECK(world.ibat > 4600 && record_file.writes == 0, "nothing onto the system's volume: %u", record_file.writes);
	record_file.refuses = true;
	record_file.on_the_root = false;
	UNTIL(logged("the record is not written"), 60);
	CHECK(logged("the record is not written") && world.ibat > 4600, "%s", log_text);
	record_file.refuses = false;
	UNTIL(recorded("the pump is started"), 60);
	CHECK(recorded("==== the phone is started") && recorded("the pump is started"), "nothing is lost: %.*s", (int)record_file.size, record_file.text);
	in_order_always();
}

/* a long file is begun anew, only its end said; and a full record ends without harm */
static void
a_long_record(void)
{
	memset(record_file.text, 'x', sizeof(record_file.text));
	record_file.size = (1u << 20) + 5000;
	record_file.there = true;
	begin("soccp=2 gauge=1 charge=3");
	UNTIL(recorded("==== the phone is started"), 60);
	CHECK(record_file.size < 1000 && logged("the last 65536 of 1053576 bytes") && logged("charge-was: xxx"), "begun anew: %u", record_file.size);
	/* (nothing is plugged in, so the driver writes nothing meanwhile) */
	while (charge_kept.end < CHARGE_RECORD_SIZE - 4000) {
		charge_note("%0390d\n", 0);
	}
	plug(CHARGER_PPS, 4);
	UNTIL(world.ibat > 4600, 90);
	UNTIL(charge_kept.full, 300);
	PASS(20);
	CHECK(charge_kept.full && charge_kept.end < CHARGE_RECORD_SIZE && record_file.size == charge_kept.end, "%u of %u in the file", record_file.size,
	    charge_kept.end);
	CHECK(world.ibat > 4600 && ON, "and the pump goes on");
	in_order_always();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "not_asked_for", not_asked_for }, { "the_limits", the_limits },
		{ "an_old_quick_charger", an_old_quick_charger }, { "a_pad", a_pad }, { "nine_volts", nine_volts },
		{ "nine_volts_that_do_not_come", nine_volts_that_do_not_come }, { "the_pump", the_pump },
		{ "no_more_than_allowed", no_more_than_allowed }, { "to_the_end", to_the_end }, { "too_warm", too_warm }, { "faults", faults },
		{ "no_voltage", no_voltage }, { "not_what_it_seems", not_what_it_seems }, { "no_pump", no_pump },
		{ "the_pmic_keeps_the_port", the_pmic_keeps_the_port }, { "the_pump_is_lost", the_pump_is_lost },
		{ "the_manager_is_lost", the_manager_is_lost }, { "the_link_is_closed", the_link_is_closed }, { "in_the_cool", in_the_cool },
		{ "the_record", the_record }, { "no_record", no_record }, { "a_long_record", a_long_record },
		{ "no_more_asked", no_more_asked },
		{ "the_gauge_is_lost", the_gauge_is_lost }, { "the_phone_goes_down", the_phone_goes_down },
		{ "switched", switched },
	};

	/* (the other file's scenarios, for the compiler) */
	(void)tells_ios; (void)after_the_boot_loader; (void)after_one_that_read; (void)the_other_list; (void)only_looked_at; (void)off_by_default;
	(void)does_not_answer; (void)opens_none; (void)no_shared_memory; (void)one_refused; (void)not_believed; (void)closed_on_us;
	(void)xiaomis_and_the_gauge; (void)no_gauge; (void)the_gauge_alone; (void)a_gauge_gone_mad; (void)the_gauge_takes_its_time;
	(void)the_gauge_holds_the_clock;
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-28s %s\n", argv[1], failures ? "FAILED" : "ok");
			fflush(NULL);
			_exit(failures ? 1 : 0);
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
