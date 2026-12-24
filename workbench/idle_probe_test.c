/*
 * What each thing left on costs with the screen off (drivers/board/idle_probe.c, idle_probe_core.h), run as a host program: a phone
 * whose power falls by a known amount with each change, and what the probe says of it. What is checked beside the figures: every change
 * is taken back, one at a time, at once when the screen goes on, and nothing is made at all while it is on.
 *
 *   idle_probe_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

static _Alignas(4096) uint8_t area[0x200000], stats[0x1000];

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	return phys == 0x81d00000 ? (vm_offset_t)area : phys == 0x0c3f0000 ? (vm_offset_t)stats : 0;
}

vm_offset_t ml_io_map_wcomb(vm_offset_t phys __unused, vm_size_t size __unused) { return 0; }    /* (no command DB: names stay addresses) */

uint32_t hakios_test_rd(vm_offset_t a) { return *(volatile uint32_t *)a; }
void hakios_test_wr(vm_offset_t a __unused, uint32_t v __unused) { abort(); }          /* (it only reads) */

#pragma GCC diagnostic ignored "-Wformat"
#define HAKIOS_MMIO_TEST 1
#define KERNEL 1
#define scnprintf snprintf
#include <sys/board/input.h>
#include "board/board.c"
#include "board/idle_probe.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the phone ------------------------------------------------------------------------------------------------------ */

static volatile uint32_t screen = 1;
static volatile int cable_mv = 4350;
static volatile bool is_on[11], lit_while_on;
static volatile unsigned made[11], together_seen;
static volatile int refuses = -1, stuck = -1;
static const int worth[11] = { 20, 10, 50, 5, 200, 150, 400, 100, 150, 60, 120 };

static bool
made_change(unsigned i, bool on)
{
	if (on && (int)i == refuses) {
		return false;
	}
	if (on && screen != 0) {
		lit_while_on = true;
	}
	is_on[i] = on;
	made[i] += on;
	return on || (int)i != stuck;
}

bool hakios_wifi_idle_looks(bool on) { return made_change(0, on); }
bool hakios_ssc_idle_looks(bool on) { return made_change(1, on); }
bool hakios_ssc_idle_hold(bool on) { return made_change(2, on); }
bool hakios_scmi_idle_looks(bool on) { return made_change(3, on); }
bool hakios_scmi_idle_floor(bool on) { return made_change(4, on); }
bool hakios_gen8_idle_bus(bool on) { return made_change(5, on); }
bool hakios_panel_scan_slow(bool on) { return made_change(6, on); }
bool hakios_panel_dark_off(bool on) { return made_change(7, on); }
bool hakios_pcie_idle_l1(bool on) { return made_change(8, on); }
bool hakios_gen8_idle_gating(bool on) { return made_change(9, on); }
bool psci_smp_cluster_retention(bool on) { return made_change(10, on); }
uint32_t hakios_backlight_power(void) { return screen; }
uint64_t hakios_cpu_idle_mach(int cpu __unused) { return mach_absolute_time(); }

static volatile bool no_figures;

static unsigned
count_on(void)
{
	unsigned n = 0;

	for (unsigned i = 0; i < 11; i++) {
		n += is_on[i];
	}
	return n;
}

/* soccp_battery.c's part: the figures of a phone that cools a little all the time */
static void *
gauge(void *p __unused)
{
	for (unsigned t = 0;; t++) {
		int mw = 3400 - (int)t / 50 + (t % 2 ? 30 : -30);

		for (unsigned i = 0; i < 11; i++) {
			mw -= is_on[i] ? worth[i] : 0;
		}
		together_seen = MAX(together_seen, count_on());
		if (!no_figures && hakios_idle_probe_sampling()) {
			int in_ma = cable_mv >= 4000 ? 990 : 0, in = cable_mv >= 4000 ? 4350 * 990 / 1000 * 90 / 100 : 0;

			hakios_idle_probe_sample(cable_mv, in_ma, 4000, (in - mw) / 4);
		}
		usleep(2000);
	}
	return NULL;
}

static bool
soon(const char *text, unsigned ms)
{
	for (unsigned i = 0; i < ms && !logged(text); i++) {
		usleep(1000);
	}
	return logged(text);
}

static void
start(const char *args)
{
	pthread_t t;

	board = "pandora";
	boot_args = args;
	probe_ms = 5;                   /* (a second of 5 ms) */
	pthread_create(&t, NULL, gauge, NULL);
	hakios_idle_probe_init();
}

/* the figure after "idle: NAME: A mW -> B mW (" */
static int
said_worth(const char *name)
{
	char key[60], *p;
	int a, b, w;

	snprintf(key, sizeof(key), "idle: %s: ", name);
	for (p = log_text; (p = strstr(p, key)) != NULL; p++) {
		if (sscanf(p + strlen(key), "%d mW -> %d mW (%d", &a, &b, &w) == 3) {
			return w;
		}
	}
	return 99999;
}

/* ---- scenarios ------------------------------------------------------------------------------------------------------- */

static void
sum(void)
{
	struct idle_sum a = { 0 }, b = { 0 }, c = { 0 };
	uint32_t doubt;

	CHECK(idle_phone_mw(4380, 940, 4070, 160) == 4117 * 90 / 100 - 651, "%d", idle_phone_mw(4380, 940, 4070, 160));
	CHECK(idle_phone_mw(0, 0, 4000, -500) == 2000, "without a cable what the battery gives");
	CHECK(idle_phone_mw(300, 900, 4000, -500) == 2000, "a port with no cable in gives nothing");
	CHECK(idle_root(0) == 0 && idle_root(99) == 9 && idle_root(100) == 10 && idle_root(~0ull) == 0xffffffffu, "the root");
	CHECK(idle_doubt(&a) == 9999 && idle_mean(&a) == 0, "nothing measured is nothing known");
	for (int i = 0; i < 32; i++) {
		idle_add(&a, 0, 0, 4000, -800 + (i & 1) * 20);
		idle_add(&b, 0, 0, 4000, -700 + (i & 1) * 20);
		idle_add(&c, 0, 0, 4000, -780 + (i & 1) * 20);
	}
	CHECK(idle_mean(&a) == 3160 && idle_worth(&a, &b, &c, &doubt) == 2760 - 3120, "%d", idle_worth(&a, &b, &c, &doubt));
	CHECK(doubt >= 40 && doubt < 60, "what the two sides differ by counts: %u", doubt);
}

static void
check_all_back(void)
{
	CHECK(count_on() == 0, "%u changes are still made", count_on());
	CHECK(!lit_while_on, "a change was made with the screen on");
}

static void
sure_ones(void)
{
	start("idle_save=0 idle_probe=1 idle_probe_s=40");
	usleep(400000);
	CHECK(!logged("begins"), "nothing while the screen is on");
	screen = 0;
	hakios_idle_probe_poke();
	CHECK(soon("the probe is through: 7 changes", 20000), "%s", log_text);
	check_all_back();
	for (unsigned i = 0; i < 6; i++) {
		CHECK(abs(said_worth(change[i].name) + worth[i]) < 25, "%s: %d", change[i].name, said_worth(change[i].name));
		CHECK(made[i] == 2, "%s was made %u times: alone and together", change[i].name, made[i]);
	}
	for (unsigned i = 6; i < 11; i++) {
		CHECK(made[i] == 0, "%s is not a sure one", change[i].name);
	}
	CHECK(abs(said_worth("all-together") + 435) < 30, "%d", said_worth("all-together"));
	CHECK(logged("idle: cpu-looks: ") && logged("not told apart"), "5 mW is under what can be told");
}

static void
every_one(void)
{
	refuses = 8;
	stuck = 10;
	cable_mv = 0;
	screen = 0;
	start("idle_save=0 idle_probe=3");
	CHECK(soon("the probe is through", 40000), "%s", log_text);
	check_all_back();
	CHECK(logged("idle: pcie-l1: not to be had here") && said_worth("pcie-l1") == 99999, "refused");
	CHECK(logged("idle: cluster: it stopped taking") && said_worth("cluster") == 99999 && made[10] == 1, "not made again");
	CHECK(abs(said_worth("scan") + 400) < 30 && abs(said_worth("gpu-gating") + 60) < 30, "%s", log_text);
	CHECK(together_seen == 9, "%u at once at the end", together_seen);
}

/* the cores' retention state restarted another port's SM8850 tablet: idle_probe=2 leaves it out */
static void
without_the_cluster(void)
{
	cable_mv = 0;
	screen = 0;
	start("idle_save=0 idle_probe=2");
	CHECK(soon("the probe is through", 40000), "%s", log_text);
	check_all_back();
	CHECK(made[9] == 2 && made[10] == 0, "gpu-gating %u times, cluster %u", made[9], made[10]);
}

static void
screen_goes_on(void)
{
	screen = 0;
	start("idle_save=0 idle_probe=1 idle_probe_only=cpu-floor");
	CHECK(soon("cpu-floor begins", 5000), "%s", log_text);
	usleep(50000);
	CHECK(is_on[4], "made");
	screen = 1;
	hakios_idle_probe_poke();
	usleep(15000);
	CHECK(!is_on[4], "taken back at once");
	CHECK(soon("cpu-floor: taken back: the screen is on", 100), "%s", log_text);
	usleep(300000);
	CHECK(!is_on[4] && made[4] == 1, "nothing until it is off again");
	screen = 0;
	hakios_idle_probe_poke();
	CHECK(soon("the probe is through: 1 change", 8000), "%s", log_text);
	CHECK(abs(said_worth("cpu-floor") + 200) < 25 && made[4] == 2, "and measured then: %d", said_worth("cpu-floor"));
	CHECK(made[0] == 0, "that one alone");
	check_all_back();
}

static void
cable_pulled(void)
{
	screen = 0;
	start("idle_save=0 idle_probe=1 idle_probe_only=sensors");
	CHECK(soon("sensors begins", 5000), "%s", log_text);
	usleep(90000);
	cable_mv = 0;
	CHECK(soon("the probe is through", 10000), "%s", log_text);
	CHECK(abs(said_worth("sensors") + 50) < 25, "both sides without a cable: %d", said_worth("sensors"));
	CHECK(made[2] == 2, "%u", made[2]);
	check_all_back();
}

static void
no_gauge(void)
{
	screen = 0;
	no_figures = true;
	start("idle_save=0 idle_probe=2");
	CHECK(soon("no figures of the battery's come", 8000), "%s", log_text);
	CHECK(!logged("begins"), "nothing changed for nothing");
	check_all_back();
}

static void
off(void)
{
	screen = 0;
	start("soccp=2 idle_save=0");
	usleep(300000);
	hakios_idle_probe_poke();
	CHECK(log_text[0] == 0 && !hakios_idle_probe_sampling(), "without the boot-arg: %s", log_text);
}

/* the savings without any boot-arg: the six sure ones, after the wait, back at once, every time */
static void
savings_by_themselves(void)
{
	start("soccp=2");
	usleep(100000);
	CHECK(count_on() == 0 && !logged("saving"), "nothing while the screen is on: %s", log_text);
	screen = 0;
	hakios_idle_probe_poke();
	usleep(10000);
	CHECK(count_on() == 0, "a short look at the lock screen: not yet");
	CHECK(soon("saving (#1): wifi-looks sensor-looks sensors cpu-looks cpu-floor gpu-bus\n", 500), "%s", log_text);
	CHECK(count_on() == 6, "%u", count_on());
	usleep(200000);
	CHECK(count_on() == 6 && made[0] == 1, "they stay, made once");
	screen = 1;
	hakios_idle_probe_poke();
	usleep(10000);
	check_all_back();
	CHECK(soon("the screen is on: all as before again", 100), "%s", log_text);
	/* off for less than the wait, and off again */
	screen = 0;
	hakios_idle_probe_poke();
	usleep(8000);
	screen = 1;
	hakios_idle_probe_poke();
	usleep(80000);
	CHECK(made[0] == 1, "off for a moment only: nothing made");
	screen = 0;
	hakios_idle_probe_poke();
	CHECK(soon("saving (#2)", 500), "%s", log_text);
	/* switched on and nobody says so: seen all the same */
	screen = 1;
	usleep(120000);
	check_all_back();
	for (unsigned i = 6; i < 11; i++) {
		CHECK(made[i] == 0, "%s wants its boot-arg", change[i].name);
	}
}

static void
savings_by_boot_arg(void)
{
	screen = 0;
	start("idle_wifi=0 idle_floor=0 idle_scan=1");
	CHECK(soon("saving (#1): sensor-looks sensors cpu-looks gpu-bus scan\n", 500), "%s", log_text);
	CHECK(logged("idle: saving: scan: "), "said before it is made");
	CHECK(!is_on[0] && !is_on[4] && is_on[6] && count_on() == 5, "%u", count_on());
	screen = 1;
	hakios_idle_probe_poke();
	usleep(10000);
	check_all_back();
}

static void
savings_refused(void)
{
	/* each boot-arg turns its own over, and no other */
	for (unsigned i = 0; i < CHANGES; i++) {
		char args[40];

		snprintf(args, sizeof(args), "%s=%d", change[i].arg, !change[i].sure);
		boot_args = args;
		(void)savings_wanted();
		for (unsigned k = 0; k < CHANGES; k++) {
			CHECK(change[k].save == (k == i ? !change[k].sure : change[k].sure), "%s: %s", args, change[k].name);
		}
	}
	refuses = 5;
	stuck = 6;
	start("idle_scan=1");
	for (unsigned i = 0; i < 8; i++) {
		screen = 0;
		hakios_idle_probe_poke();
		usleep(60000);
		CHECK(!is_on[5] && is_on[0], "round %u", i);
		screen = 1;
		hakios_idle_probe_poke();
		usleep(130000);
		CHECK(!is_on[0] && !is_on[6], "round %u: not back", i);
	}
	CHECK(logged("idle: saving: gpu-bus: not to be had here, 5 times"), "%s", log_text);
	CHECK(logged("idle: saving: scan COULD NOT BE TAKEN BACK (idle_scan=0"), "%s", log_text);
	CHECK(made[6] == 1 && made[0] == 8, "%u %u", made[6], made[0]);
}

/* both: the probe first, with nothing saved, then the savings */
static void
savings_after_the_probe(void)
{
	screen = 0;
	start("idle_probe=1 idle_probe_only=cpu-floor");
	CHECK(soon("cpu-floor begins", 5000) && count_on() <= 1, "%s", log_text);
	CHECK(soon("the probe is through", 8000) && soon("saving (#1): wifi-looks", 1000), "%s", log_text);
	CHECK(count_on() == 6, "%u", count_on());
	screen = 1;
	hakios_idle_probe_poke();
	usleep(10000);
	check_all_back();
}

static void
who_slept(void)
{
	static struct sleep_look a, b;
	uint32_t *w = (uint32_t *)(stats + 0x48);

	w[0] = 0x64736f61; w[1] = 5; w[8] = 0x64737863; w[9] = 7; w[16] = 0x00726464; w[17] = 9;
	w = (uint32_t *)(stats + 0x200);
	w[0] = DDR_MAGIC; w[1] = 2; w[2] = 547u << 16 | 1; w[6] = 4200u << 16 | 2;
	stats_at = (vm_offset_t)stats;
	look_who_sleeps(&a);
	*(uint32_t *)(stats + 0x48 + 36) = 10;                  /* CX off three times more */
	w[4] = 19200 * 1000;                                    /* a second at the first speed */
	look_who_sleeps(&b);
	b.at = a.at + (b.at - a.at);
	nanoseconds_to_absolutetime(2000000000ull, &b.at);
	b.at += a.at;
	say_who_slept(&a, &b);
	CHECK(logged("CX off 3, memory off 0") && logged("modem ?"), "%s", log_text);
	CHECK(logged("(547 MHz) 50 %") && !logged("4200 MHz"), "%s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenario[] = {
		{ "sum", sum }, { "off", off }, { "sure_ones", sure_ones }, { "every_one", every_one }, { "without_the_cluster", without_the_cluster }, { "screen_goes_on", screen_goes_on },
		{ "cable_pulled", cable_pulled }, { "no_gauge", no_gauge }, { "who_slept", who_slept },
		{ "savings_by_themselves", savings_by_themselves }, { "savings_by_boot_arg", savings_by_boot_arg },
		{ "savings_refused", savings_refused }, { "savings_after_the_probe", savings_after_the_probe },
	};

	for (unsigned i = 0; i < sizeof(scenario) / sizeof(scenario[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenario[i].name);
		} else if (strcmp(argv[1], scenario[i].name) == 0) {
			scenario[i].run();
			printf("%s: %s\n", scenario[i].name, failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc >= 2;
}
