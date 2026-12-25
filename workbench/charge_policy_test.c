/*
 * The decisions of a 17 Pro's charging (drivers/board/charge_policy.h) gone through whole: every temperature, every voltage, every
 * kind of charger; and the pump's voltage regulated against a battery of resistors.
 *
 *   charge_policy_test SCENARIO
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "board/charge_policy.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct charge_limits
limits(int hundredths, int mv, uint32_t type, uint32_t source)
{
	struct charge_latch latch = { .band = -1 };
	struct charge_limits l;

	charge_limits_for(hundredths, mv, type, source, 1500, &latch, &l);
	return l;
}

static void
the_tables(void)
{
	struct charge_limits l;

	for (int i = 1; i < CHARGE_BANDS; i++) {
		CHECK(charge_bands[i].low_c == charge_bands[i - 1].high_c, "band %d begins where the one before ends", i);
	}
	l = limits(2500, 3900, CHARGER_DCP, 0);
	CHECK(l.enable && l.icl_ma == 1600 && l.ichg_ma == 2000 && l.vterm_mv == 4470 && l.iterm_ma == 333, "a wall charger: %u %u %u %u", l.icl_ma,
	    l.ichg_ma, l.vterm_mv, l.iterm_ma);
	l = limits(2500, 3900, CHARGER_PD, 3000);
	CHECK(l.icl_ma == 1600 && l.ichg_ma == 3000, "PD: %u %u", l.icl_ma, l.ichg_ma);
	CHECK(limits(2500, 3900, CHARGER_PD, 1200).icl_ma == 1200, "never more than it offers");
	CHECK(limits(2500, 3900, CHARGER_PPS, 0).icl_ma == 500, "nor much when that is not known");
	CHECK(limits(2500, 3900, CHARGER_SDP, 0).icl_ma == 1500 && limits(2500, 3900, CHARGER_UNKNOWN, 0).icl_ma == 500, "a computer, and nothing known");
	CHECK(limits(2500, 3900, 99, 0).icl_ma == 500, "a type out of the list");
	CHECK(limits(500, 3900, CHARGER_PD, 3000).ichg_ma == 728 && limits(500, 4100, CHARGER_PD, 3000).ichg_ma == 607 &&
	    limits(500, 4300, CHARGER_PD, 3000).ichg_ma == 485, "5 degrees, in three stages");
	CHECK(!limits(-1500, 3900, CHARGER_PD, 3000).enable && !limits(5600, 3900, CHARGER_PD, 3000).enable, "frozen, and hot: not at all");
	CHECK(!limits(2500, 4560, CHARGER_PD, 3000).enable, "4.56 V: not at all");
	CHECK(limits(5000, 3900, CHARGER_PD, 3000).vterm_mv == 4060 && !limits(5000, 4050, CHARGER_PD, 3000).enable, "50 degrees: to 4.04 V");
}

/* whatever the readings and whatever came before them, the limits stay under this phone's own */
static void
everything(void)
{
	struct charge_latch latch = { .band = -1 };
	uint32_t seed = 1;

	for (int n = 0; n < 2000000; n++) {
		struct charge_limits l;
		int t, mv, own;

		seed = seed * 1103515245u + 12345u;
		t = (int)(seed >> 8) % 9000 - 2000;
		seed = seed * 1103515245u + 12345u;
		mv = 2500 + (int)(seed >> 8) % 2300;
		seed = seed * 1103515245u + 12345u;
		charge_limits_for(t, mv, (seed >> 8) % 20, (seed >> 13) % 5001, 1500, &latch, &l);
		for (own = 0; own + 1 < CHARGE_BANDS && t >= charge_bands[own].high_c * 100; own++) {
		}
		CHECK(l.ichg_ma <= 3000 && l.icl_ma <= 1600 && l.vterm_mv <= 4490 && l.iterm_ma >= 90, "%d %d: %u %u", t, mv, l.ichg_ma, l.icl_ma);
		CHECK(!(l.enable && (t < -1000 || t >= 5500 || mv >= CHARGE_OVER_MV)), "%d %d: on", t, mv);
		CHECK(!l.enable || l.ichg_ma <= charge_bands[own].stage[0].ma, "%d %d: %u is more than the band's", t, mv, l.ichg_ma);
		CHECK(!(t >= 4800 && l.vterm_mv > 4060), "%d: to %u mV", t, l.vterm_mv);
		CHECK(!(l.enable && t >= 4800 && mv >= 4040), "%d %d: on", t, mv);
		if (failures > 5) {
			return;
		}
	}
}

/* no flapping at an edge */
static void
edges(void)
{
	struct charge_latch latch = { .band = -1 };
	struct charge_limits l;

	charge_limits_for(2500, 3900, CHARGER_PD, 3000, 0, &latch, &l);
	charge_limits_for(4800, 3900, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(l.vterm_mv == 4060, "48 degrees: at once");
	charge_limits_for(4700, 3900, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(l.vterm_mv == 4060, "47: still");
	charge_limits_for(4599, 3900, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(l.vterm_mv == 4450, "under 46: no more");
	charge_limits_for(1000, 3950, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(l.ichg_ma == 1214, "the second stage");
	charge_limits_for(1000, 3880, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(l.ichg_ma == 1214, "a little lower: still");
	charge_limits_for(1000, 3840, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(l.ichg_ma == 1750, "the first again");
	charge_limits_for(5000, 4045, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(!l.enable, "hot and at its end");
	charge_limits_for(5000, 3950, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(!l.enable, "still");
	charge_limits_for(5000, 3900, CHARGER_PD, 3000, 0, &latch, &l);
	CHECK(l.enable, "150 mV lower: again");
}

static void
offers(void)
{
	const struct charge_pdo p[CHARGE_PDOS] = { { 5000, 5000, 3000, 0 }, { 9000, 9000, 2220, 0 }, { 3300, 5900, 3000, 0 }, { 3300, 11000, 2500, 0 },
		{ 3300, 11000, 60000, 0 } };
	const struct charge_pdo small[CHARGE_PDOS] = { { 5000, 5000, 3000, 0 }, { 3300, 5900, 3000, 0 }, { 3300, 11000, 1500, 0 } };

	CHECK(charge_fixed(p, 9000) == 2220 && charge_fixed(p, 5000) == 3000 && charge_fixed(p, 12000) == 0, "the fixed ones");
	CHECK(charge_pps(p, 3900) == &p[3], "the one that goes to 11 V, not the one that cannot be true");
	CHECK(charge_offers_any(p) && charge_offers_any(small) && !charge_offers_any(&(const struct charge_pdo[2 * CHARGE_PDOS]){ [0] = { 3300, 11000, 60000, 0 } }[0]),
	    "offers, and none to be believed");
	CHECK(charge_type_for(CHARGER_PD, false, 0) == CHARGER_PD && charge_type_for(CHARGER_PD, false, CHARGE_SILENT_ROUNDS) == CHARGER_HVDCP2 &&
	    charge_type_for(CHARGER_PD, true, 9) == CHARGER_PD && charge_type_for(CHARGER_SDP, false, 9) == CHARGER_SDP, "PD without offers");
	CHECK(charge_from_a_pad(CHARGER_UNKNOWN, 10980, false) && !charge_from_a_pad(CHARGER_UNKNOWN, 5000, false) &&
	    !charge_from_a_pad(CHARGER_UNKNOWN, 9000, true) && !charge_from_a_pad(CHARGER_PD, 9000, false), "a pad");
	CHECK(charge_pps(small, 3900) == NULL, "5.9 V are too little, and so are 1.5 A");
}

/* the pump against a battery: a charger's voltage, a cable, the pump, a cell with its resistance, a phone that takes some */
static void
regulated(void)
{
	const struct charge_pdo offer = { 3300, 11000, 3000, 0 };

	for (int cell = 3500; cell <= 4400; cell += 30) {
		for (int cable = 80; cable <= 300; cable += 110) {
			double ocv = cell, ibat = 0, ibus = 0, vbat = cell;
			int request = pump_request(cell * 2 + PUMP_MORE_MV, cell, &offer), most_ma = 0, most_mv = 0, moves = 0, last = 0;

			for (int s = 0; s < 400; s++) {
				const int load = s % 50 < 25 ? 300 : 900, target = pump_target(3000, (int)vbat, 5000);
				double volts = request;

				ibus = (volts - 2 * ocv + 2 * load * .03) / (cable / 1000. + 4 * .03 + 4 * .01);
				ibus = ibus < 0 ? 0 : ibus > 3000 ? 3000 : ibus;
				ibat = 2 * ibus - load;
				vbat = ocv + ibat * .03;
				most_ma = ibat > most_ma ? (int)ibat : most_ma;
				most_mv = vbat > most_mv ? (int)vbat : most_mv;
				int step = pump_step((int)vbat, (int)ibat, (int)ibus, target, pump_bus_most(target, offer.max_ma));
				moves += s > 100 && step != 0 && last != 0 && (step > 0) != (last > 0);
				last = step != 0 ? step : last;
				request = pump_request(request + step, (int)vbat, &offer);
				CHECK(request <= PUMP_MOST_MV && request % 20 == 0, "%d asked", request);
			}
			CHECK(most_ma <= 5700, "cell %d, cable %d: %d mA", cell, cable, most_ma);
			CHECK(most_mv <= PUMP_END_MV + 45, "cell %d, cable %d: %d mV", cell, cable, most_mv);
			CHECK(cell > 4200 || cable > 200 || ibus > 2100, "cell %d, cable %d: only %d mA of the port", cell, cable, (int)ibus);
			CHECK(moves <= 40, "cell %d, cable %d: up and down %d times", cell, cable, moves);
		}
	}
	for (int t = -2000; t < 9000; t += 10) {
		for (int mv = 3000; mv < 4600; mv += 20) {
			CHECK(pump_target(t, mv, 18000) <= PUMP_MOST_MA && pump_target(t, mv, 3000) <= 3000, "%d %d", t, mv);
		}
	}
	CHECK(pump_target(4100, 3900, 6000) == 3000 && pump_target(4300, 3900, 6000) == 2000, "warm: less");
	CHECK(!pump_may_start(50, 3900, 4200) && !pump_may_start(50, 3900, 1499) && !pump_may_start(91, 3900, 2500) &&
	    !pump_may_start(5, 3400, 2500) && pump_may_start(50, 3900, 2500), "when it may start");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "the_tables", the_tables }, { "everything", everything }, { "edges", edges }, { "offers", offers }, { "regulated", regulated },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-12s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
