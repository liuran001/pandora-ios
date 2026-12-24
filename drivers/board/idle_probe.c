/*
 * What is left on while the phone does nothing. 2026-12-22, for pandora. Two halves over one table (change[]):
 *
 * THE SAVINGS. SAVE_S (5) seconds after the screen went off (hw.backlight.power 0) each of them is made, and taken back at once when
 * it goes on, each with a boot-arg of its own. On, unless its boot-arg says 0:
 *
 *   idle_wifi=0           the Wi-Fi's thread looks every 1 ms, not every 20 on a silent network
 *   idle_sensor_looks=0   the sensors' thread every 2 ms, not 20
 *   idle_sensors=0        accelerometer, gyroscope, compass and barometer stream on (raise to wake, proximity and light always do)
 *   idle_looks=0          the speed governors look every 20 ms, not every 100 at the lowest speed
 *   idle_floor=0          the cores keep the lowest speed they have with the screen on
 *   idle_gpu_bus=0        the GPU keeps 5.3 GB/s of the memory's bandwidth while nothing is drawn
 *
 * Off, unless its boot-arg says 1 (never tried on this phone; the last line "idle: saving: NAME" is the one that did it):
 *
 *   idle_scan=1           the picture goes to the dark panel once a second, not 120 times
 *   idle_panel=1          the panel's own display-off command
 *   idle_gating=1         the GPU's own clock gating
 *   idle_pcie=1           the Wi-Fi's PCIe link may rest (ASPM L1)
 *   idle_cluster=1        a group of idle cores goes into its retention state. NOT to be tried: another port's SM8850 tablet lost its cores
 *                         and restarted by itself, about 1.5 times an hour, for no measurable gain (y700-gen5-macos docs/baldur-idle.md)
 *
 *   idle_save=0           none of them. With idle_probe=N they begin when the probe is through.
 *
 * THE PROBE (boot-arg idle_probe=N), what each is worth:
 *
 * With the screen off and the processors idle a 17 Pro used about 3.4 W under iOS (USB 4.1 W in, 0.7 W of it into the battery) and
 * stayed at 60 degrees; asleep it uses a few hundredths of that. Which of the things left on is worth how much cannot be read
 * out of the source. So this makes one change after another while the screen is off, each for idle_probe_s seconds (40), takes it back,
 * and says what the phone used with it and without it, before and after:
 *
 *   idle: NAME: X mW -> Y mW (-Z, give or take W) ...
 *
 *   idle_probe=1    the savings that are on by themselves
 *   idle_probe=2    ... and the others, a register put back as it was found, but never tried on this phone: should one
 *                   stop something (the picture, the Wi-Fi, the GPU, a core), it stays stopped until the phone is started again.
 *                   Each says "begins" before it is made: the last such line is the one that did it
 *   idle_probe=3    ... and the group of cores' retention state (idle_cluster above: it may restart the phone)
 *   idle_probe_only=NAME    that one alone (of any kind)
 *   idle_probe_s=N  seconds a stretch (20 to 600)
 *
 * Read only for the power: the charger's and the gauge's figures (board/soccp_battery.c; soccp=2 gauge=1 are needed). Nothing is
 * asked of voltages, charging or thermal limits. The screen going on takes the change back at once and the probe waits for the next time it
 * is off. When all are through it makes all that worked together, says that too, and ends.
 *
 * THE CENSUS (boot-arg vote_census=1; needs nothing of the above): half a minute into the first dark stretches a line of what this kernel has asked
 * of RPMh and not taken back (board/rpmh_votes.h), and when the screen goes on again who slept meanwhile. Nothing is changed.
 *
 * Also said, only read: how long the other processors slept (their sleep counters in the shared memory) and how often the SoC
 * itself did (qcom,rpmh-stats of the device tree). Layouts: Linux drivers/soc/qcom/qcom_stats.c.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "smem.h"
#include "idle_probe_core.h"
#include "cmd_db.h"
#include "rpmh_votes.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

extern uint32_t hakios_backlight_power(void);
extern bool hakios_panel_scan_slow(bool on);            /* board/backlight.c */
extern bool hakios_panel_dark_off(bool on);
extern bool hakios_scmi_idle_floor(bool on);            /* board/scmi_perf.c */
extern bool hakios_scmi_idle_looks(bool on);
extern bool hakios_wifi_idle_looks(bool on);            /* board/pk.c */
extern bool hakios_pcie_idle_l1(bool on);               /* board/pcie.c */
extern bool hakios_ssc_idle_hold(bool on);              /* board/ssc_sm8850.h */
extern bool hakios_ssc_idle_looks(bool on);
extern bool hakios_gen8_idle_gating(bool on);           /* board/adreno_gen8.c */
extern bool psci_smp_cluster_retention(bool on);        /* arch/arm64/kernel/psci_smp.c */
extern uint64_t hakios_cpu_idle_mach(int cpu);

void hakios_idle_probe_init(void);
void hakios_idle_probe_poke(void);
bool hakios_idle_probe_sampling(void);
void hakios_idle_probe_sample(int32_t in_mv, int32_t in_ma, int32_t mv, int32_t ma);

extern bool hakios_gen8_idle_bus(bool on);

struct idle_change {
	const char *name, *what;
	bool (*set)(bool on);                   /* false: it is not to be had here, and nothing was changed */
	bool sure;                              /* idle_probe=1 makes it as well, and the screen's going off unless its boot-arg is 0 */
	const char *arg;
	bool worked;
	uint8_t tries;
	bool save, saving;                      /* the savings: wanted; made now */
	uint8_t refused;
};

static struct idle_change change[] = {
	{ "wifi-looks", "the Wi-Fi's thread looks every 20 ms on a silent network, not every ms", hakios_wifi_idle_looks, true, "idle_wifi", false, 0, false, false, 0 },
	{ "sensor-looks", "the sensors' thread looks every 20 ms, not every 2", hakios_ssc_idle_looks, true, "idle_sensor_looks", false, 0, false, false, 0 },
	{ "sensors", "accel, gyro, mag and pressure are not streamed", hakios_ssc_idle_hold, true, "idle_sensors", false, 0, false, false, 0 },
	{ "cpu-looks", "the speed governors look every 100 ms at rest, not every 20", hakios_scmi_idle_looks, true, "idle_looks", false, 0, false, false, 0 },
	{ "cpu-floor", "both groups of cores may go down to the firmware's lowest speed", hakios_scmi_idle_floor, true, "idle_floor", false, 0, false, false, 0 },
	{ "gpu-bus", "no memory bandwidth is held for a GPU with nothing to do", hakios_gen8_idle_bus, true, "idle_gpu_bus", false, 0, false, false, 0 },
	{ "scan", "the picture is sent to the panel once a second, not 120 times", hakios_panel_scan_slow, false, "idle_scan", false, 0, false, false, 0 },
	{ "panel-off", "the panel's own display-off command", hakios_panel_dark_off, false, "idle_panel", false, 0, false, false, 0 },
	{ "pcie-l1", "the Wi-Fi's PCIe link may rest (ASPM L1)", hakios_pcie_idle_l1, false, "idle_pcie", false, 0, false, false, 0 },
	{ "gpu-gating", "the GPU's own clock gating", hakios_gen8_idle_gating, false, "idle_gating", false, 0, false, false, 0 },
	{ "cluster", "a group of cores that are all idle: its retention state, PLL off", psci_smp_cluster_retention, false, "idle_cluster", false, 0, false, false, 0 },
};
#define CHANGES         (sizeof(change) / sizeof(change[0]))
#define TRIES           3                       /* a change interrupted that often is left out */

static uint32_t probe_level, probe_s = 40;
static uint32_t probe_ms = 1000;                /* what a second is (the host test's is shorter) */
#define SETTLE_S        8                       /* of a stretch, not measured: the charger's loop and the gauge's own mean */
#define DARK_S          30                      /* the screen off this long before anything begins */

static LCK_GRP_DECLARE(probe_group, "hakios-idle-probe");
static LCK_MTX_DECLARE(probe_lock, &probe_group);
static struct idle_sum probe_sum;               /* under the lock */
static uint32_t probe_cable;                    /* samples of it with a cable in */
static volatile bool probe_sampling;
static char probe_wait;
static bool idle_runs;                          /* there is a thread to be woken */

/* ---- the power's figures, from soccp_battery.c's thread: it alone talks to the gauge and the charger ---------------- */

bool
hakios_idle_probe_sampling(void)
{
	return probe_sampling;
}

void
hakios_idle_probe_sample(int32_t in_mv, int32_t in_ma, int32_t mv, int32_t ma)
{
	lck_mtx_lock(&probe_lock);
	if (probe_sampling) {
		idle_add(&probe_sum, in_mv, in_ma, mv, ma);
		probe_cable += in_mv >= IDLE_CABLE_MV;
	}
	lck_mtx_unlock(&probe_lock);
}

/* the screen was switched (board/backlight.c) */
void
hakios_idle_probe_poke(void)
{
	if (idle_runs) {
		thread_wakeup(&probe_wait);
	}
}

static bool
dark(void)
{
	return hakios_backlight_power() == 0;
}

/* that many seconds in the dark; false as soon as the screen is on */
static bool
wait_dark(uint32_t seconds)
{
	uint64_t end, now;

	clock_interval_to_deadline(seconds * probe_ms, NSEC_PER_MSEC, &end);
	while ((now = mach_absolute_time()) < end) {
		uint64_t ns;

		absolutetime_to_nanoseconds(end - now, &ns);
		assert_wait_timeout(&probe_wait, THREAD_UNINT, (uint32_t)MIN(ns / NSEC_PER_MSEC + 1, 1000), NSEC_PER_MSEC);
		if (!dark()) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			return false;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	return dark();
}

/* ---- who sleeps (only read) ----------------------------------------------------------------------------------------- */

#define STATS_PHYS      0x0c3f0000u             /* qcom,rpmh-stats-v4 of the device tree, 0x400 bytes */
#define STATS_SIZE      0x400u
#define DDR_MAGIC       0xa1157a75u
#define DDR_MODES       20u
#define PROBE_SMEM      0x81d00000u             /* qcom,smem (board/soccp_battery.c) */
#define PROBE_SMEM_SIZE 0x00200000u

struct sleep_stats {
	uint32_t type, count;
	uint64_t entered, left, slept;          /* 19.2 MHz */
};

static const struct {
	const char *name;
	uint16_t host;
	uint32_t item;
} sleeper[] = {                                 /* (qcom_stats.c; adsp_island: Android's) */
	{ "modem", 1, 605 }, { "adsp", 2, 606 }, { "adsp_island", 2, 613 }, { "cdsp", 5, 607 },
};
#define SLEEPERS        (sizeof(sleeper) / sizeof(sleeper[0]))
#define SOC_STATES      3                       /* aosd, cxsd, ddr */

struct sleep_look {
	struct sleep_stats other[SLEEPERS];
	bool there[SLEEPERS];
	struct sleep_stats soc[SOC_STATES];
	uint32_t ddr_modes, ddr_name[DDR_MODES];
	uint64_t ddr_time[DDR_MODES];
	uint64_t at;
};

static vm_offset_t stats_at, probe_smem;

static uint64_t
rd_long(vm_offset_t a)
{
	uint32_t low = rd(a);

	return low | (uint64_t)rd(a + 4) << 32;
}

static void
look_who_sleeps(struct sleep_look *l)
{
	static const uint32_t name[SOC_STATES] = { 0x64736f61, 0x64737863, 0x00726464 };        /* "aosd" "cxsd" "ddr" */

	bzero(l, sizeof(*l));
	l->at = mach_absolute_time();
	for (unsigned i = 0; probe_smem != 0 && i < SLEEPERS; i++) {
		struct hakios_smem area = { (const volatile uint8_t *)probe_smem, PROBE_SMEM_SIZE };
		uint32_t size = 0, offset = hakios_smem_item(&area, 0, sleeper[i].host, sleeper[i].item, &size);

		l->there[i] = offset != 0 && size >= sizeof(l->other[i]) &&
		    hakios_smem_peek(&area, offset, &l->other[i], sizeof(l->other[i]));
	}
	for (uint32_t o = 0; stats_at != 0 && o + 32 <= STATS_SIZE; o += 8) {
		uint32_t word = rd(stats_at + o);

		for (unsigned s = 0; s < SOC_STATES; s++) {
			if (word == name[s] && l->soc[s].type == 0) {
				l->soc[s].type = word;
				l->soc[s].count = rd(stats_at + o + 4);
				l->soc[s].slept = rd_long(stats_at + o + 24);
			}
		}
		if (word == DDR_MAGIC && l->ddr_modes == 0) {
			uint32_t modes = MIN(rd(stats_at + o + 4), DDR_MODES);

			for (uint32_t m = 0; m < modes && o + 8 + 16 * m + 16 <= STATS_SIZE; m++) {
				l->ddr_name[m] = rd(stats_at + o + 8 + 16 * m);
				l->ddr_time[m] = rd_long(stats_at + o + 8 + 16 * m + 8);
				l->ddr_modes = m + 1;
			}
		}
	}
}

static uint32_t
percent(uint64_t ticks, uint64_t ms)
{
	return ms != 0 ? (uint32_t)MIN(ticks / 192 / ms, 100) : 0;     /* 19200 ticks a ms */
}

static void
say_who_slept(const struct sleep_look *was, const struct sleep_look *is)
{
	char line[400];
	size_t n = 0;
	uint64_t ns, ms;

	absolutetime_to_nanoseconds(is->at - was->at, &ns);
	ms = ns / NSEC_PER_MSEC;
	line[0] = 0;
	for (unsigned i = 0; i < SLEEPERS && n < sizeof(line) - 1; i++) {
		if (!is->there[i]) {
			n += scnprintf(line + n, sizeof(line) - n, " %s ?;", sleeper[i].name);
			continue;
		}
		n += scnprintf(line + n, sizeof(line) - n, " %s %u %% (%u times%s);", sleeper[i].name,
		    percent(is->other[i].slept - was->other[i].slept, ms), is->other[i].count - was->other[i].count,
		    is->other[i].entered > is->other[i].left ? ", asleep now" : "");
	}
	say("idle: who slept in %llu ms:%s the SoC (%s): all off %u times, CX off %u, memory off %u\n", ms, line,
	    is->soc[0].type != 0 ? "its counters" : "NO counters found", is->soc[0].count - was->soc[0].count,
	    is->soc[1].count - was->soc[1].count, is->soc[2].count - was->soc[2].count);
	n = 0;
	line[0] = 0;
	for (uint32_t m = 0; m < is->ddr_modes && n < sizeof(line) - 1; m++) {
		uint64_t ticks = is->ddr_time[m] - was->ddr_time[m];

		if (ticks != 0) {
			/* (its name: a frequency plan and MHz, or a low-power state: as it is) */
			n += scnprintf(line + n, sizeof(line) - n, " %#x (%u MHz) %u %%", is->ddr_name[m], is->ddr_name[m] >> 16,
			    percent(ticks, ms));
		}
	}
	say("idle: the memory's time, %u modes:%s\n", is->ddr_modes, line[0] ? line : is->ddr_modes ? " nothing counted" : " no table found");
}

/* ---- the census of our own votes ---------------------------------------------------------------------------------------- */

static struct { volatile uint32_t address, data, times; } vote[VOTES_MOST];
static volatile uint32_t votes_lost;
static uint32_t census;                         /* boot-arg vote_census */

void
hakios_vote_note(uint32_t address, uint32_t data)
{
	if (address == 0) {
		return;
	}
	for (unsigned i = 0; i < VOTES_MOST; i++) {
		if (vote[i].address != address && (vote[i].address != 0 || (!os_atomic_cmpxchg(&vote[i].address, 0u, address, acq_rel) &&
		    vote[i].address != address))) {
			continue;
		}
		vote[i].data = data;
		vote[i].times++;
		return;
	}
	votes_lost++;
}

/* the name and the kind of what RPMh knows by that address (a regulator's is its first of a few) */
static unsigned
vote_name(const struct cmd_db_header *db, uint32_t size, uint32_t address, char name[9])
{
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned s = 0; s < CMD_DB_SLAVES; s++) {
			const struct cmd_db_entry *e;

			for (unsigned i = 0; (e = hakios_cmd_db_entry(db, size, s, i)) != NULL; i++) {
				if (e->address == address || (pass == 1 && db->slave[s].id == CMD_DB_VRM && e->address == (address & ~0xfu))) {
					memcpy(name, e->id, 8);
					name[8] = 0;
					return db->slave[s].id;
				}
			}
		}
	}
	strlcpy(name, "?", 9);
	return 0;
}

static void
say_votes(void)
{
	const struct hakios_board *b = hakios_board();
	const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);
	char line[300] = "";
	size_t n = 0;
	unsigned held = 0, noted = 0;

	for (unsigned i = 0; i < VOTES_MOST && vote[i].address != 0; i++) {
		const uint32_t data = vote[i].data;
		char name[9];
		unsigned kind = vote_name(db, b->rpmh.cmd_db_size, vote[i].address, name);

		noted++;
		if (!hakios_vote_holds(kind, vote[i].address, data)) {
			continue;
		}
		held++;
		n += scnprintf(line + n, sizeof(line) - n, kind == CMD_DB_BCM ? " %s=%#x" : " %s=%u", name, kind == CMD_DB_BCM ? data & 0x3fff : data);
		if (n > sizeof(line) - 40) {
			say("idle: our votes:%s\n", line);
			n = 0;
			line[0] = 0;
		}
	}
	say("idle: our votes:%s; %u held of %u resources we ever asked for%s\n", line, held, noted, votes_lost != 0 ? " (THE TABLE IS FULL)" : "");
}

static void
census_loop(__unused void *argument, __unused wait_result_t result)
{
	static struct sleep_look first, second;

	for (uint32_t round = 0;;) {
		if (!wait_dark(DARK_S)) {
			assert_wait_timeout(&probe_wait, THREAD_UNINT, 10 * probe_ms, NSEC_PER_MSEC);
			if (dark()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		if (++round > 10 && round % 10 != 0) {  /* (the first ten dark stretches, then one in ten) */
			while (wait_dark(DARK_S)) {
			}
			continue;
		}
		say_votes();
		look_who_sleeps(&first);
		/* (the screen on, or an hour) */
		for (unsigned i = 0; i < 3600 / DARK_S && wait_dark(DARK_S); i++) {
		}
		look_who_sleeps(&second);
		say_who_slept(&first, &second);
	}
}

/* ---- the measurement ------------------------------------------------------------------------------------------------- */

static uint64_t
processors_idle(unsigned *count)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle = 0;

	*count = topology != NULL ? topology->num_cpus : 0;
	for (unsigned i = 0; i < *count; i++) {
		idle += hakios_cpu_idle_mach((int)i);
	}
	return idle;
}

/* one stretch measured: false when the screen went on, the cable was put in or pulled, or there were no figures */
static bool
stretch(struct idle_sum *sum, uint32_t *busy_ms)
{
	unsigned cpus;
	uint64_t idle, began, ns;
	uint32_t cabled;
	bool whole;

	bzero(sum, sizeof(*sum));
	if (!wait_dark(SETTLE_S)) {
		return false;
	}
	lck_mtx_lock(&probe_lock);
	bzero(&probe_sum, sizeof(probe_sum));
	probe_cable = 0;
	probe_sampling = true;
	lck_mtx_unlock(&probe_lock);
	idle = processors_idle(&cpus);
	began = mach_absolute_time();
	whole = wait_dark(probe_s - SETTLE_S);
	idle = processors_idle(&cpus) - idle;
	began = (mach_absolute_time() - began) * cpus;          /* (of all the processors together) */
	absolutetime_to_nanoseconds(began > idle ? began - idle : 0, &ns);
	*busy_ms = (uint32_t)(ns / NSEC_PER_MSEC);
	lck_mtx_lock(&probe_lock);
	probe_sampling = false;
	*sum = probe_sum;
	cabled = probe_cable;
	lck_mtx_unlock(&probe_lock);
	return whole && sum->n >= (probe_s - SETTLE_S) / 4 && (cabled == 0 || cabled == sum->n);
}

static bool
cable_in(const struct idle_sum *s)
{
	return s->in != 0;
}

static void
say_worth(const char *name, const struct idle_sum *before, const struct idle_sum *with, const struct idle_sum *after, uint32_t busy)
{
	uint32_t doubt;
	int32_t worth = idle_worth(before, with, after, &doubt);

	say("idle: %s: %d mW -> %d mW (%s%d, give or take %u%s); without it %d before, %d after; USB in %lld, into the battery %lld; "
	    "the processors worked %u ms\n", name, (idle_mean(before) + idle_mean(after)) / 2, idle_mean(with), worth > 0 ? "+" : "", worth,
	    doubt, (uint32_t)(worth < 0 ? -worth : worth) <= doubt ? ": not told apart" : "", idle_mean(before), idle_mean(after),
	    with->in / with->n, with->battery / with->n, busy);
}

static bool
all_set(bool on)
{
	bool good = true;

	/* (back in the other order) */
	for (unsigned i = 0; i < CHANGES; i++) {
		struct idle_change *c = &change[on ? i : CHANGES - 1 - i];

		if (c->worked) {
			good = c->set(on) && good;
		}
	}
	return good || on;
}

static struct idle_change together = { "all-together", "every change that worked, at once", all_set, true, NULL, false, 0, false, false, 0 };

static bool
wanted(const struct idle_change *c, const char *only)
{
	return only[0] != 0 ? strcmp(only, c->name) == 0 : c->sure || probe_level >= (c->set == psci_smp_cluster_retention ? 3 : 2);
}

static void
probe_thread(__unused void *argument, __unused wait_result_t result)
{
	static struct sleep_look first, second;
	struct idle_sum before, with, after;
	char only[24] = "";
	uint32_t busy = 0, silent = 0, done = 0;
	bool have_before = false, slept_said = false;

	(void)PE_parse_boot_arg_str("idle_probe_only", only, sizeof(only));
	for (unsigned at = 0; at <= CHANGES;) {
		struct idle_change *c = at < CHANGES ? &change[at] : &together;

		if (at < CHANGES ? !wanted(c, only) : done < 2) {
			at++;
			continue;
		}
		if (!have_before) {
			while (!wait_dark(DARK_S)) {
				assert_wait_timeout(&probe_wait, THREAD_UNINT, 1000, NSEC_PER_MSEC);
				thread_block(THREAD_CONTINUE_NULL);
			}
			if (!slept_said) {
				look_who_sleeps(&first);
			}
			if (!stretch(&before, &busy)) {
				if (dark() && before.n < (probe_s - SETTLE_S) / 4 && ++silent == 3) {
					say("idle: no figures of the battery's come (soccp=2 gauge=1 are needed): nothing is measured\n");
					return;
				}
				continue;
			}
			have_before = true;
			if (!slept_said) {
				slept_said = true;
				look_who_sleeps(&second);
				say_who_slept(&first, &second);
				say("idle: nothing changed: %d mW (give or take %u); USB in %lld, into the battery %lld; %u readings; "
				    "the processors worked %u ms\n", idle_mean(&before), idle_doubt(&before), before.in / before.n,
				    before.battery / before.n, before.n, busy);
			}
		}
		if (c->tries++ >= TRIES) {
			say("idle: %s: interrupted %u times: left out\n", c->name, TRIES);
			at++;
			continue;
		}
		say("idle: %s begins: %s\n", c->name, c->what);
		if (!c->set(true)) {
			say("idle: %s: not to be had here\n", c->name);
			at++;
			continue;
		}
		if (!stretch(&with, &busy)) {
			(void)c->set(false);
			say("idle: %s: taken back: %s\n", c->name, dark() ? "the cable or the figures changed" : "the screen is on");
			have_before = false;
			continue;
		}
		if (!c->set(false)) {
			say("idle: %s: it stopped taking on the way, or cannot be taken back (the lines before this one): not counted\n", c->name);
			have_before = false;
			at++;
			continue;
		}
		{
			uint32_t busy_after;

			if (!stretch(&after, &busy_after) || cable_in(&before) != cable_in(&with) || cable_in(&with) != cable_in(&after)) {
				have_before = false;
				continue;
			}
		}
		say_worth(c->name, &before, &with, &after, busy);
		c->worked = true;
		done++;
		before = after;
		at++;
	}
	say("idle: the probe is through: %u changes measured\n", done);
}

/* ---- the savings ------------------------------------------------------------------------------------------------------- */

#define SAVE_S          5                       /* the screen off this long: a glance at the lock screen costs nothing */
#define SAVE_SAYS       20                      /* that many rounds are told whole; after them one in SAVE_SAYS */
#define SAVE_REFUSALS   5                       /* not to be had so often in a row (no Wi-Fi yet, no GPU): not asked again */

static bool
savings_wanted(void)
{
	uint32_t all = 1, on[CHANGES];
	bool any = false;

	for (unsigned i = 0; i < CHANGES; i++) {
		on[i] = change[i].sure;
	}
	/* (in change[]'s order, each by its name: tools/bootargs.py finds them so) */
	(void)PE_parse_boot_argn("idle_wifi", &on[0], sizeof(on[0]));
	(void)PE_parse_boot_argn("idle_sensor_looks", &on[1], sizeof(on[1]));
	(void)PE_parse_boot_argn("idle_sensors", &on[2], sizeof(on[2]));
	(void)PE_parse_boot_argn("idle_looks", &on[3], sizeof(on[3]));
	(void)PE_parse_boot_argn("idle_floor", &on[4], sizeof(on[4]));
	(void)PE_parse_boot_argn("idle_gpu_bus", &on[5], sizeof(on[5]));
	(void)PE_parse_boot_argn("idle_scan", &on[6], sizeof(on[6]));
	(void)PE_parse_boot_argn("idle_panel", &on[7], sizeof(on[7]));
	(void)PE_parse_boot_argn("idle_pcie", &on[8], sizeof(on[8]));
	(void)PE_parse_boot_argn("idle_gating", &on[9], sizeof(on[9]));
	(void)PE_parse_boot_argn("idle_cluster", &on[10], sizeof(on[10]));
	(void)PE_parse_boot_argn("idle_save", &all, sizeof(all));
	for (unsigned i = 0; i < CHANGES; i++) {
		change[i].save = all != 0 && on[i] != 0;
		any = any || change[i].save;
	}
	return any;
}

/* those made are taken back, the last first; one that cannot be is tried again, and said */
static void
savings_back(void)
{
	for (unsigned i = CHANGES; i-- > 0;) {
		struct idle_change *c = &change[i];

		for (unsigned tries = 1; c->saving; tries++) {
			if (c->set(false)) {
				c->saving = false;
			} else if (tries == 5) {
				say("idle: saving: %s COULD NOT BE TAKEN BACK (%s=0 leaves it out): not made again\n", c->name, c->arg);
				c->saving = c->save = false;
			} else {
				delay_for_interval(20, NSEC_PER_MSEC);
			}
		}
	}
}

static void
save_loop(void)
{
	uint32_t round = 0;

	for (;;) {
		char line[200] = "";
		size_t n = 0;
		uint64_t began, ns;
		bool tell;

		if (!wait_dark(SAVE_S)) {
			/* (on: until the next switch; looked at now and then all the same) */
			assert_wait_timeout(&probe_wait, THREAD_UNINT, 10 * probe_ms, NSEC_PER_MSEC);
			if (dark()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		tell = round < SAVE_SAYS || round % SAVE_SAYS == 0;
		round++;
		for (unsigned i = 0; i < CHANGES && dark(); i++) {
			struct idle_change *c = &change[i];

			if (!c->save) {
				continue;
			}
			if (!c->sure && round <= 3) {
				say("idle: saving: %s: %s\n", c->name, c->what);       /* (before it is made: were it the last line) */
			}
			c->saving = c->set(true);
			if (c->saving) {
				c->refused = 0;
				n += scnprintf(line + n, sizeof(line) - n, " %s", c->name);
			} else if (++c->refused == SAVE_REFUSALS) {
				say("idle: saving: %s: not to be had here, %u times: not asked again\n", c->name, SAVE_REFUSALS);
				c->save = false;
			}
		}
		if (tell) {
			say("idle: the screen is off: saving (#%u):%s\n", round, line[0] ? line : " nothing");
		}
		began = mach_absolute_time();
		while (dark()) {
			assert_wait_timeout(&probe_wait, THREAD_UNINT, 10 * probe_ms, NSEC_PER_MSEC);
			if (!dark()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				break;
			}
			thread_block(THREAD_CONTINUE_NULL);
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		savings_back();
		if (tell) {
			say("idle: the screen is on: all as before again, after %llu s\n", ns / NSEC_PER_SEC);
		}
	}
}

static bool savings;

static void
idle_thread(void *argument, wait_result_t result)
{
	if (probe_level != 0) {
		probe_thread(argument, result);
	}
	if (savings) {
		save_loop();
	}
}

void
hakios_idle_probe_init(void)
{
	thread_t thread;

	if (!hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {       /* (the feature that says the SoC is an SM8850) */
		return;
	}
	(void)PE_parse_boot_argn("idle_probe", &probe_level, sizeof(probe_level));
	savings = savings_wanted();
	(void)PE_parse_boot_argn("vote_census", &census, sizeof(census));
	if (census != 0) {
		stats_at = ml_io_map(STATS_PHYS, STATS_SIZE);
		probe_smem = ml_io_map(PROBE_SMEM, PROBE_SMEM_SIZE);
		idle_runs = true;
		if (kernel_thread_start(census_loop, NULL, &thread) == KERN_SUCCESS) {
			thread_set_thread_name(thread, "vote census");
			thread_deallocate(thread);
		}
	}
	if (probe_level == 0 && !savings) {
		return;
	}
	idle_runs = true;
	if (probe_level == 0) {
		goto start;
	}
	(void)PE_parse_boot_argn("idle_probe_s", &probe_s, sizeof(probe_s));
	probe_s = MIN(MAX(probe_s, 20), 600);
	stats_at = ml_io_map(STATS_PHYS, STATS_SIZE);
	probe_smem = ml_io_map(PROBE_SMEM, PROBE_SMEM_SIZE);
	say("idle: idle_probe=%u: from the screen's going off on, one change after another, %u s each; leave the phone alone for about %u min\n",
	    probe_level, probe_s, (2 * probe_s * (probe_level >= 2 ? 12 : 7) + probe_s + 59) / 60 + 1);
start:
	if (kernel_thread_start(idle_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "idle saver");
		thread_deallocate(thread);
	}
}
