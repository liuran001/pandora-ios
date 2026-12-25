/*
 * How much a 17 Pro's battery may be charged with: numbers and decisions only, nothing is touched here, so that a host test can go
 * through all of it (workbench/charge_policy_test.c). The hands are charge_control.h.
 *
 * The numbers are this phone's own, from its device tree (pandora's dtbo: mca_buckchg_jeita, mca_strategy_buckchg_class,
 * mca_strategy_quick_charge). How they are used is Xiaomi's charge manager ("MCA", GPL-2.0, published for a SM8735 phone in
 * github.com/xiaomi-onyx-dev/android_kernel_xiaomi_sm8735, 09a5a27: mca_buckchg_jeita.c, mca_strategy_buckchg.c,
 * mca_strategy_quickchg.c), and the shape of charge_band_for() and charge_limits_for() is iola1999's for the Xiaomi K90
 * (github.com/iola1999/hackios-redmi-k90-annibale: annibale_battery.c), whose port charges with it.
 *
 * Where this differs from Xiaomi's, it charges with less, never with more:
 *   - the "fast" tables with 4.52 V (FFC) are not used
 *   - a warmer or colder band's limits hold from its edge on, not from the edge and two degrees more
 *   - the pump gives up at 45 degrees (theirs: 48) and slows down from 38 on, and its voltage ends at 4.44 V (theirs: up to 4.485)
 */
#ifndef HAKIOS_CHARGE_POLICY_H
#define HAKIOS_CHARGE_POLICY_H

/* the charger's type as the charge manager says it (property 0x2000c): enum xm_charger_type */
enum charger_type {
	CHARGER_UNKNOWN, CHARGER_SDP, CHARGER_CDP, CHARGER_DCP, CHARGER_FLOAT, CHARGER_HVDCP2, CHARGER_HVDCP3, CHARGER_HVDCP3_B,
	CHARGER_HVDCP3P5, CHARGER_TYPEC, CHARGER_PD, CHARGER_PD_VERIFY, CHARGER_PPS, CHARGER_13, CHARGER_ACA, CHARGER_OCP, CHARGER_TYPES
};

static inline bool
charger_is_pd(uint32_t type)
{
	return type >= CHARGER_PD && type <= CHARGER_PPS;
}

/* ---- the PMIC's own charger ------------------------------------------------------------------------------------------ */

struct charge_limits {
	bool enable;
	uint32_t icl_ma, ichg_ma, vterm_mv, iterm_ma;   /* from the port, into the battery, the voltage it ends at, the current it ends at */
};

struct charge_latch {
	int band;                       /* the last decision's; -1 before the first */
	int stage;
	bool hot_stop, over;
};

#define CHARGE_BAND_MIDDLE      8       /* 23 to 35 degrees: the others are restrictions of it */
#define CHARGE_STAGE_BACK_MV    50      /* a stage is gone back to only this far under its edge */
#define CHARGE_ITERM_MORE_MA    30      /* pmic_iterm_compensation */
#define CHARGE_HOT_VTERM_MV     4200    /* a band that ends below this: charging stops just before its voltage, and goes on 150 mV lower */
#define CHARGE_HOT_STOP_MV      20
#define CHARGE_HOT_RESUME_MV    150
#define CHARGE_OVER_MV          4550    /* never this much, whatever the table says ... */
#define CHARGE_OVER_BACK_MV     4480    /* ... and on again from here */

struct charge_band {
	int8_t low_c, high_c;           /* [low, high) */
	uint8_t low_more, high_more;    /* how far out of it a band is kept, on the way to the middle */
	uint16_t vterm_mv, iterm_ma;
	struct { uint16_t up_to_mv, ma; } stage[3];     /* the last one: up_to_mv 0 */
};

/* jeita_para with its para_* */
static const struct charge_band charge_bands[] = {
	{ INT8_MIN, -10, 0, 2, 4480, 60, { { 0, 0 } } },
	{ -10, -2, 0, 2, 4480, 60, { { 4000, 242 }, { 0, 121 } } },
	{ -2, 3, 0, 2, 4480, 121, { { 4000, 485 }, { 0, 303 } } },
	{ 3, 8, 0, 2, 4490, 303, { { 4000, 728 }, { 4200, 607 }, { 0, 485 } } },
	{ 8, 13, 0, 2, 4490, 303, { { 3900, 1750 }, { 0, 1214 } } },
	{ 13, 15, 0, 2, 4490, 303, { { 3900, 3642 }, { 0, 2350 } } },
	{ 15, 18, 0, 2, 4470, 303, { { 4150, 4000 }, { 0, 2350 } } },
	{ 18, 23, 0, 1, 4470, 303, { { 4150, 4000 }, { 0, 1942 } } },
	{ 23, 35, 0, 0, 4470, 303, { { 0, 4000 } } },
	{ 35, 43, 1, 0, 4450, 303, { { 0, 4000 } } },
	{ 43, 48, 1, 0, 4450, 303, { { 0, 4000 } } },
	{ 48, 55, 2, 0, 4060, 303, { { 0, 3035 } } },
	{ 55, INT8_MAX, 2, 2, 4060, 303, { { 0, 0 } } },
};
#define CHARGE_BANDS            ((int)(sizeof(charge_bands) / sizeof(charge_bands[0])))

/*
 * From the port and into the battery, by the charger's type: in_* and chg_* of mca_strategy_buckchg_class. The quick chargers of
 * Qualcomm's (HVDCP) are left at 5 V, where they are a wall charger like others. A computer's port (SDP) is the caller's to say:
 * Xiaomi's 500 mA are less than this phone needs to stay awake, and the PMIC takes less by itself when the port's voltage sags.
 */
static const struct { uint16_t icl_ma, ichg_ma; } charge_inputs[CHARGER_TYPES] = {
	{ 500, 500 }, { 500, 500 }, { 900, 900 }, { 1600, 2000 }, { 1000, 1000 },
	{ 1200, 2000 }, { 1600, 2000 }, { 1600, 2000 }, { 1600, 2000 }, { 1600, 2000 },
	{ 1600, 3000 }, { 1600, 3000 }, { 1600, 3000 }, { 500, 500 }, { 500, 500 }, { 1000, 1000 },
};

/* The band of a temperature. The last one is kept a little out of its edges, but only on the way to the middle: a stricter one takes
 * over at once */
static inline int
charge_band_for(int hundredths, int last)
{
	int band = 0, away, was_away;

	while (band + 1 < CHARGE_BANDS && hundredths >= charge_bands[band].high_c * 100) {
		band++;
	}
	if (last < 0 || last >= CHARGE_BANDS || last == band) {
		return band;
	}
	away = band > CHARGE_BAND_MIDDLE ? band - CHARGE_BAND_MIDDLE : CHARGE_BAND_MIDDLE - band;
	was_away = last > CHARGE_BAND_MIDDLE ? last - CHARGE_BAND_MIDDLE : CHARGE_BAND_MIDDLE - last;
	if (away < was_away && hundredths >= (charge_bands[last].low_c - charge_bands[last].low_more) * 100 &&
	    hundredths < (charge_bands[last].high_c + charge_bands[last].high_more) * 100) {
		return last;
	}
	return band;
}

/*
 * What the PMIC's charger is told, for the battery's temperature and voltage and the charger's type. `source_ma': what a PD charger
 * offers at the voltage in use (0: not known); `computer_ma': what a computer's port may be asked for.
 */
static inline void
charge_limits_for(int hundredths, int mv, uint32_t type, uint32_t source_ma, uint32_t computer_ma, struct charge_latch *latch,
    struct charge_limits *l)
{
	int band = charge_band_for(hundredths, latch->band), stage = 0;
	const struct charge_band *b = &charge_bands[band];
	const uint32_t t = type < CHARGER_TYPES ? type : CHARGER_UNKNOWN;
	uint32_t icl = charge_inputs[t].icl_ma, ichg = charge_inputs[t].ichg_ma;

	while (b->stage[stage].up_to_mv != 0 && mv > b->stage[stage].up_to_mv) {
		stage++;
	}
	if (band == latch->band && stage < latch->stage && mv > b->stage[latch->stage - 1].up_to_mv - CHARGE_STAGE_BACK_MV) {
		stage = latch->stage;
	}
	latch->band = band;
	latch->stage = stage;
	if (b->vterm_mv > CHARGE_HOT_VTERM_MV || mv < b->vterm_mv - CHARGE_HOT_RESUME_MV) {
		latch->hot_stop = false;
	} else if (mv >= b->vterm_mv - CHARGE_HOT_STOP_MV) {
		latch->hot_stop = true;
	}
	if (mv >= CHARGE_OVER_MV) {
		latch->over = true;
	} else if (mv <= CHARGE_OVER_BACK_MV) {
		latch->over = false;
	}
	if (type == CHARGER_SDP && computer_ma != 0) {
		icl = computer_ma;
		ichg = computer_ma > ichg ? computer_ma : ichg;
	}
	if (charger_is_pd(type)) {
		icl = source_ma == 0 ? 500 : source_ma < icl ? source_ma : icl;
	}
	l->enable = b->stage[stage].ma != 0 && !latch->hot_stop && !latch->over;
	l->icl_ma = icl;
	l->ichg_ma = b->stage[stage].ma < ichg ? b->stage[stage].ma : ichg;
	l->vterm_mv = b->vterm_mv;
	l->iterm_ma = b->iterm_ma + CHARGE_ITERM_MORE_MA;
}

/* ---- what a PD charger offers ------------------------------------------------------------------------------------------ */

/* one offer, as the charge manager hands it on (property 0x21014): a fixed voltage has the same least and most */
struct charge_pdo {
	uint32_t min_mv, max_mv, max_ma, more;
};
#define CHARGE_PDOS             7

static inline bool
charge_pdo_good(const struct charge_pdo *p)
{
	return p->min_mv >= 3000 && p->max_mv >= p->min_mv && p->max_mv <= 50000 && p->max_ma >= 100 && p->max_ma <= 10000;
}

/* the current offered at this fixed voltage; 0: it is not offered */
static inline uint32_t
charge_fixed(const struct charge_pdo *p, uint32_t mv)
{
	for (int i = 0; i < CHARGE_PDOS; i++) {
		if (charge_pdo_good(&p[i]) && p[i].min_mv == mv && p[i].max_mv == mv) {
			return p[i].max_ma;
		}
	}
	return 0;
}

static inline bool
charge_offers_any(const struct charge_pdo *p)
{
	for (int i = 0; i < CHARGE_PDOS; i++) {
		if (charge_pdo_good(&p[i])) {
			return true;
		}
	}
	return false;
}

/*
 * The type the limits go by. A quick charger of Qualcomm's with a USB-A socket is reported as PD (10) although it offers nothing
 * (lakemonth/ios-hyper, a Xiaomi 17 with an MDY-10-EX), and a PD charger whose offers are not known is given 500 mA only. One that has
 * offered nothing for CHARGE_SILENT_ROUNDS rounds is taken for what it is: an old quick charger at 5 V.
 */
#define CHARGE_SILENT_ROUNDS    2

static inline uint32_t
charge_type_for(uint32_t type, bool offers, unsigned silent_rounds)
{
	return charger_is_pd(type) && !offers && silent_rounds >= CHARGE_SILENT_ROUNDS ? CHARGER_HVDCP2 : type;
}

/*
 * Power that no cable brings: a wireless pad's receiver holds the bus at some 11 V, and the charge manager knows no charger's type
 * (as lakemonth/ios-hyper found it). Its limits are the manager's own business. `nine': the 9 V are ours.
 */
#define CHARGE_PAD_MV           7000

static inline bool
charge_from_a_pad(uint32_t type, uint32_t bus_mv, bool nine)
{
	return type == CHARGER_UNKNOWN && !nine && bus_mv >= CHARGE_PAD_MV;
}

/* ---- the pump (2:1) ------------------------------------------------------------------------------------------------------ */

#define PUMP_RATIO              2
#define PUMP_MORE_MV            300             /* asked for over twice the battery's voltage at first (div_delta_volt) */
#define PUMP_MOST_MORE_MV       900             /* ... and at most, whatever the cable loses */
#define PUMP_MOST_MV            10500           /* never asked for more: the chip's own guard is at 12000 */
#define PUMP_MOST_MA            6000            /* into the battery: 3 A of the cable, which every USB-C cable carries */
#define PUMP_END_MV             4440            /* the battery's voltage is held here ... */
#define PUMP_END_MA             1500            /* ... and under this much current the PMIC goes on alone (cp_switch_pmic_th) */
#define PUMP_START_PERCENT      90
#define PUMP_START_MV_LEAST     3500
#define PUMP_START_MV_MOST      4400
#define PUMP_START_C100_LEAST   1500
#define PUMP_START_C100_MOST    4200
#define PUMP_STOP_C100_LEAST    1300
#define PUMP_STOP_C100_MOST     4500
#define PUMP_STOP_MV            4500
#define PUMP_STEP_MV            20              /* a step of PPS */

/* the offer a pump of 2:1 can work from: a voltage that can be set (PPS), up to what a full battery needs; NULL: none */
static inline const struct charge_pdo *
charge_pps(const struct charge_pdo *p, int battery_mv)
{
	const struct charge_pdo *best = NULL;

	for (int i = 0; i < CHARGE_PDOS; i++) {
		if (charge_pdo_good(&p[i]) && p[i].min_mv != p[i].max_mv && p[i].max_ma >= 2000 &&
		    (int)p[i].min_mv <= battery_mv * PUMP_RATIO && (int)p[i].max_mv >= PUMP_END_MV * PUMP_RATIO + PUMP_MORE_MV &&
		    (best == NULL || p[i].max_ma > best->max_ma)) {
			best = &p[i];
		}
	}
	return best;
}

static inline bool
pump_may_start(int percent, int mv, int hundredths)
{
	return percent <= PUMP_START_PERCENT && mv >= PUMP_START_MV_LEAST && mv <= PUMP_START_MV_MOST && hundredths >= PUMP_START_C100_LEAST &&
	    hundredths < PUMP_START_C100_MOST;
}

/*
 * The current wanted into the battery: what the owner allows (`most'), less in the cold as normal_para_15_18 and _18_23 have it
 * (their later stage alone is under 6 A; `mv' is the highest voltage of this run), and less as the pack gets warm: that part is this port's own.
 */
static inline int
pump_target(int hundredths, int mv, int most)
{
	int ma = most < PUMP_MOST_MA ? most : PUMP_MOST_MA;
	int cap = hundredths < 1500 ? 2400 : hundredths < 2300 && mv > 4145 ? 2400 : hundredths < 1800 && mv > 3995 ? 4800 :
	    hundredths >= 4200 ? 2000 : hundredths >= 4000 ? 3000 : hundredths >= 3800 ? 4000 : PUMP_MOST_MA;

	return ma < cap ? ma : cap;
}

/*
 * ... and what may come through the cable for it: the phone lives on it as well, so somewhat more than half of what the battery is to
 * get; never more than the cable's 3 A, nor so much that the charger's own limit would hold it (then its voltage falls)
 */
static inline int
pump_bus_most(int target_ma, uint32_t offered_ma)
{
	int ma = target_ma / PUMP_RATIO + 500;

	ma = ma < PUMP_MOST_MA / PUMP_RATIO ? ma : PUMP_MOST_MA / PUMP_RATIO;
	return ma < (int)offered_ma - 150 ? ma : (int)offered_ma - 150;
}

/*
 * How far the voltage asked for is moved (mV), once a second: up while there is room under every limit, down when one is passed. The
 * battery's voltage comes first; 20 mV of the charger's are some 200 mA of the battery's.
 */
static inline int
pump_step(int mv, int ma, int bus_ma, int target_ma, int bus_most_ma)
{
	int room = target_ma - ma, bus_room = (bus_most_ma - bus_ma) * PUMP_RATIO;

	if (bus_room < room) {
		room = bus_room;
	}
	if (mv >= PUMP_END_MV + 20 || room < -500) {
		return -3 * PUMP_STEP_MV;
	}
	if (mv >= PUMP_END_MV || room < -100) {
		return -PUMP_STEP_MV;
	}
	if (mv >= PUMP_END_MV - 15 || room <= 250) {
		return 0;
	}
	return (room > 2000 ? 3 : room > 800 ? 2 : 1) * PUMP_STEP_MV;
}

/* the voltage asked for, held to what the charger offers and to what makes sense at this voltage of the battery's */
static inline int
pump_request(int request_mv, int battery_mv, const struct charge_pdo *offer)
{
	int least = battery_mv * PUMP_RATIO + 40, most = battery_mv * PUMP_RATIO + PUMP_MOST_MORE_MV;

	most = most < PUMP_MOST_MV ? most : PUMP_MOST_MV;
	most = most < (int)offer->max_mv ? most : (int)offer->max_mv;
	request_mv = request_mv < least ? least : request_mv;
	request_mv = request_mv > most ? most : request_mv;
	return request_mv / PUMP_STEP_MV * PUMP_STEP_MV;
}

#endif /* HAKIOS_CHARGE_POLICY_H */
