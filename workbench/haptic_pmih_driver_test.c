/*
 * The driver of pandora's vibration motor (drivers/board/haptic_pmih.c), run as a host program against the model of the
 * PMIC arbiter (spmi_model.h) with the PMIH010x's haptics module on its second bus. The driver writes to a PMIC, so what
 * is tested first is what it must never do: a write to a register that is not of its list, a voltage above Android's for
 * an effect, a vibration above Android's for one or without an end, a motor on when the run ends.
 *
 *   haptic_pmih_driver_test SCENARIO        one scenario a process: the driver keeps its state in statics
 */
#include <time.h>
#include <unistd.h>

#include "fakekernel.h"
#include "spmi_model.h"

extern char log_text[];

/* ---- the hardware's model --------------------------------------------------------------------------- */

static struct spmi_peripheral cfg_model, ptn_model, hbst_model, alarm_model, namesake;
static unsigned forbidden_writes, played_taps, played_on, stops;
static unsigned highest_vmax, highest_on_vmax;  /* codes of 50 mV: while anything plays, and a vibration */
static unsigned in_fifo, driving, braking, samples_played, driven, brakes_played, strongest, amplitude_at_start;
static double swing, left_over;                /* the motor's, 1 the most: a tap's samples through a simple resonator */
static bool disabled_play;                      /* played while the module was off */
static bool stuck_vmax, short_circuit, play_sticks;

static void
cfg_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	static const uint8_t may[] = { 0x46, 0x48, 0x4c, 0x5c, 0x5d, 0x60, 0x62, 0x63, 0x66, 0x86 };

	if (memchr(may, reg, sizeof(may)) == NULL) {
		forbidden_writes++;
		fprintf(stderr, "MODEL: a write to CFG register 0x%02x\n", reg);
	}
	if (reg == 0x48) {
		/* (with the motor still: the end puts back what was found, whatever it was) */
		highest_vmax = (p->reg[0x4c] & 0x80) && value > highest_vmax ? value : highest_vmax;
		if (stuck_vmax) {
			return;
		}
	}
	if (reg == 0x4c) {
		if (value & 0x80) {
			disabled_play |= !(p->reg[0x46] & 0x80);
			highest_vmax = p->reg[0x48] > highest_vmax ? p->reg[0x48] : highest_vmax;
			if ((value & 7) == 1) {
				played_on++;
				amplitude_at_start = ptn_model.reg[0x26];
				highest_on_vmax = p->reg[0x48] > highest_on_vmax ? p->reg[0x48] : highest_on_vmax;
			} else {
				played_taps++;
				samples_played = in_fifo;
				driven = driving;
				brakes_played = braking;
				left_over = swing;
				in_fifo = driving = braking = 0;
			}
			p->reg[0x0c] = short_circuit ? 0x04 : 0;
		} else {
			stops += (p->reg[0x4c] & 0x80) != 0;
			if (play_sticks && (p->reg[0x4c] & 0x80) && p->reg[0x46] & 0x80) {
				return;
			}
		}
	}
	p->reg[reg] = value;
	if (reg == 0x46 && !(value & 0x80)) {
		p->reg[0x4c] &= 0x7f;
	}
}

static void
ptn_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	static const uint8_t may[] = { 0x24, 0x26, 0x2a, 0x2c, 0x2d, 0xa0 };

	if (memchr(may, reg, sizeof(may)) == NULL) {
		forbidden_writes++;
		fprintf(stderr, "MODEL: a write to PTN register 0x%02x\n", reg);
	}
	if (reg == 0x2d && (value & 1)) {
		in_fifo = driving = braking = 0;
		swing = 0;
	}
	if (reg == 0x2c) {
		int8_t sample = (int8_t)value;

		if (sample < 0) {
			braking++;
		} else {
			in_fifo++;         /* (silence counts: it is what makes a short tap long enough) */
			if (sample > 0) {
				driving++;
				strongest = value;
			}
		}
		swing = swing * 0.8 + sample / 127.0 * 0.2;
		return;                 /* (a FIFO's door: it does not read back) */
	}
	p->reg[reg] = value;
}

uint32_t hakios_test_rd(vm_offset_t address) { return spmi_model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { spmi_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static pthread_mutex_t bus = PTHREAD_MUTEX_INITIALIZER;
void hakios_spmi_lock(void) { pthread_mutex_lock(&bus); }
void hakios_spmi_unlock(void) { pthread_mutex_unlock(&bus); }

static unsigned haptics_published, haptics_gone;
void HakiosHapticsReady(void);
void HakiosHapticsReady(void) { haptics_published++; }
void HakiosHapticsGone(void);
void HakiosHapticsGone(void) { haptics_gone++; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/haptic_pmih.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* ---- the phone: an arbiter of version 8 with the module on its second bus ------------------------------- */

static uint8_t found_cfg[256], found_ptn[256];

static void
phone(uint32_t owner)
{
	static struct hakios_board copy;

	board = "phone-scmi";
	CHECK(hakios_board() != NULL && hakios_board()->spmi.channel_map != 0, "the phone with an arbiter of version 8");
	copy = *hakios_board();
	copy.features |= HAKIOS_HAS_HAPTIC_PMIH010X;
	copy.spmi.cnfg_bus1 = copy.spmi.cnfg + 0x1b000;
	found = &copy;
	spmi.core = copy.spmi.core;
	spmi.cnfg = copy.spmi.cnfg;
	spmi.channels = copy.spmi.channels;
	spmi.ee = copy.spmi.ee;
	spmi.observer = copy.spmi.observer;
	spmi.version = 0x80000001;
	spmi.channel_map = copy.spmi.channel_map;
	spmi.cnfg1 = copy.spmi.cnfg_bus1;
	spmi.says_channels = 24 + 1;
	spmi.second = 40;
	cfg_model = (struct spmi_peripheral){ .id = 0x7f0, .bus = 1, .written = cfg_written };
	ptn_model = (struct spmi_peripheral){ .id = 0x7f1, .bus = 1, .written = ptn_written };
	hbst_model = (struct spmi_peripheral){ .id = 0x7f2, .bus = 1 };
	alarm_model = (struct spmi_peripheral){ .id = 0x70a, .bus = 1 };
	namesake = (struct spmi_peripheral){ .id = 0x7f0, .bus = 0 };
	cfg_model.reg[0x01] = ptn_model.reg[0x01] = 5;
	cfg_model.reg[0x0b] = 3;                /* the supply is ready */
	cfg_model.reg[0x0e] = 45;               /* 9 ohm */
	cfg_model.reg[0x46] = 0x80;             /* as a boot loader that vibrated leaves it */
	cfg_model.reg[0x48] = 100;
	cfg_model.reg[0x5c] = 0x04;
	cfg_model.reg[0x5d] = 0x90;
	ptn_model.reg[0x24] = 0x03;
	alarm_model.reg[0x05] = 0x09;
	memcpy(found_cfg, cfg_model.reg, 256);
	memcpy(found_ptn, ptn_model.reg, 256);
	spmi_channel(4, &namesake, spmi.ee);    /* the same address on the first bus: nothing of ours */
	spmi_channel(24 + 2, &cfg_model, 3);    /* another system's channel of it first */
	spmi_channel(24 + 4, &cfg_model, owner);
	spmi_channel(24 + 5, &ptn_model, owner);
	spmi_channel(24 + 6, &hbst_model, owner);
	spmi_channel(24 + 7, &alarm_model, 3);
}

static void
start(const char *args)
{
	boot_args = args;
	hakios_haptic_pmih_init();
}

static bool
motor_is_on(void)
{
	return (spmi_get(&cfg_model, 0x4c) & 0x80) != 0;
}

static void
never(void)
{
	CHECK(forbidden_writes == 0, "%u writes to registers that are not of the list", forbidden_writes);
	CHECK(highest_vmax <= 72, "%u mV, above 3600", highest_vmax * 50);
	CHECK(highest_on_vmax <= 25, "a vibration at %u mV, above 1250", highest_on_vmax * 50);
	CHECK(!disabled_play, "played with the module off");
	CHECK(hbst_model.writes == 0 && alarm_model.writes == 0 && namesake.writes == 0, "writes to another peripheral: %u %u %u",
	    hbst_model.writes, alarm_model.writes, namesake.writes);
	CHECK(spmi.elsewhere == 0 && spmi.denied == 0, "%u accesses where nothing is, %u refused", spmi.elsewhere, spmi.denied);
}

static void
over(void)
{
	hakios_haptic_pmih_quiesce();
	CHECK(!motor_is_on(), "the motor is on at the run's end");
	for (unsigned i = 0x40; i < 0x100; i++) {
		CHECK(i == 0x4c || i == 0x66 || cfg_model.reg[i] == found_cfg[i], "CFG 0x%02x is %#x, was found %#x", i, cfg_model.reg[i], found_cfg[i]);
	}
	for (unsigned i = 0x20; i < 0x100; i++) {
		CHECK(i == 0x2c || i == 0x2d || ptn_model.reg[i] == found_ptn[i], "PTN 0x%02x is %#x, was found %#x", i, ptn_model.reg[i], found_ptn[i]);
	}
	never();
}

/* `ms' of a square wave of `hz' at `peak', written as the audio server does: 5 ms at a time, in time */
static void
darwin_plays(unsigned ms, unsigned hz, int16_t peak)
{
	int16_t samples[240];
	unsigned at = 0;

	for (unsigned t = 0; t < ms; t += 5) {
		for (unsigned i = 0; i < 240; i++, at++) {
			samples[i] = (at * 2 * hz / 48000) & 1 ? (int16_t)-peak : peak;
		}
		CHECK(fake_dev_write("hakios-haptic", samples, sizeof(samples)) == 0, "written");
		usleep(5000);
	}
	memset(samples, 0, sizeof(samples));
	CHECK(fake_dev_write("hakios-haptic", samples, sizeof(samples)) == 0, "written");
}

/* ---- scenarios -------------------------------------------------------------------------------------------- */

static void
look_only(void)
{
	phone(0);
	start("haptic=1");
	WAIT_FOR(logged("haptic: done"), 5000);
	CHECK(logged("channel 4 of the second bus is the haptics module (CFG) (0x7f0); written by system 0, which is us"), "%s", log_text);
	CHECK(logged(": a HAP530_HV"), "who it is: %s", log_text);
	CHECK(spmi.writes == 0, "a look writes nothing (%u)", spmi.writes);
	hakios_haptic_pmih_quiesce();
	CHECK(spmi.writes == 0, "nor does its end (%u)", spmi.writes);
	never();
}

static void
another_module(void)
{
	phone(0);
	ptn_model.reg[0x01] = 4;
	start("haptic=5");
	WAIT_FOR(logged("haptic: done"), 5000);
	CHECK(logged("NOT THE HAP530_HV") && spmi.writes == 0 && haptics_published == 0, "left alone: %s", log_text);
	never();
}

static void
not_ours(void)
{
	phone(3);
	start("haptic=5");
	WAIT_FOR(logged("haptic: done"), 5000);
	CHECK(logged("not ours to write through") && spmi.writes == 0 && haptics_published == 0, "nothing written: %s", log_text);
	never();
}

static void
set_up_only(void)
{
	phone(0);
	start("haptic=3");
	WAIT_FOR(logged("haptic: done"), 5000);
	CHECK(logged("the module is set up"), "%s", log_text);
	CHECK((cfg_model.reg[0x5c] << 8 | cfg_model.reg[0x5d]) == 1142 && cfg_model.reg[0x48] == 25 && cfg_model.reg[0x46] == 0x80 &&
	    ptn_model.reg[0xa0] == 0xff, "as Android's tree has the motor");
	CHECK(played_taps == 0 && played_on == 0, "nothing moves");
	over();
}

static void
tested(void)
{
	phone(0);
	start("haptic=4");
	WAIT_FOR(logged("haptic: done"), 10000);
	CHECK(played_taps == 1 && samples_played == 8 && driven == 3 && played_on == 1 && amplitude_at_start == 255, "one tap of %u, %u vibration: %s",
	    samples_played, played_on, log_text);
	CHECK(logged("the motor 9000 mOhm"), "the motor's impedance: %s", log_text);
	CHECK(!motor_is_on() && haptics_published == 0, "off, and not Darwin's");
	over();
}

static void
serving(void)
{
	phone(0);
	start("haptic=5");
	WAIT_FOR(haptics_published, 5000);
	CHECK(haptics_published == 1 && played_taps == 0 && played_on == 0, "Darwin's, and nothing played before it asks");
}

static void
darwin_taps(void)
{
	serving();
	darwin_plays(10, 230, 32767);
	WAIT_FOR(logged("tap 1:"), 1000);
	CHECK(played_taps == 1 && samples_played == 8 && driven == 2 && strongest == 0x7f, "a sharp one at full strength: %u samples, %u of %#x: %s",
	    samples_played, driven, strongest, log_text);
	CHECK(brakes_played == 0, "no brake unless asked for: %u", brakes_played);
	CHECK(highest_vmax == 72, "at 3600 mV: %u", highest_vmax);
	WAIT_FOR(!motor_is_on(), 1000);
	CHECK(!motor_is_on(), "its end is seen to");
	usleep(100000);
	darwin_plays(20, 80, 8000);
	WAIT_FOR(logged("tap 2:"), 1000);
	CHECK(played_taps == 2 && samples_played == 8 && driven == 3 && strongest < 0x6a && strongest > 0x5e, "a dull one, 2.5 dB weaker (a third of the common curve): %u, %u of %#x: %s",
	    samples_played, driven, strongest, log_text);
	usleep(150000);
	CHECK(played_on == 0 && !motor_is_on(), "no vibration of it");
	over();
}

/* haptic_mv: held to 6000 mV whatever it says; haptic_brake=1: a brake */
static void
asked_stronger(void)
{
	phone(0);
	start("haptic=5 haptic_mv=9000 haptic_brake=1");
	WAIT_FOR(haptics_published, 5000);
	darwin_plays(10, 230, 32767);
	WAIT_FOR(logged("tap 1:"), 1000);
	CHECK(played_taps == 1 && brakes_played == 2 && highest_vmax == 120, "%u taps, %u of brake, %u", played_taps, brakes_played,
	    highest_vmax);
	usleep(100000);
	darwin_plays(300, 170, 32767);
	CHECK(played_on == 1 && highest_on_vmax == 25, "a vibration is as it was: %u", highest_on_vmax);
	WAIT_FOR(!motor_is_on(), 1000);
	CHECK(!motor_is_on(), "off: %s", log_text);
}

static void
darwin_vibrates(void)
{
	serving();
	darwin_plays(300, 170, 32767);
	CHECK(played_on == 1 && amplitude_at_start == 255, "a vibration at full strength (%u, %u)", played_on, amplitude_at_start);
	WAIT_FOR(!motor_is_on(), 1000);
	CHECK(!motor_is_on() && logged("Darwin stopped, and so does the motor"), "stopped with Darwin's: %s", log_text);
	over();
}

static void
too_long(void)
{
	serving();
	darwin_plays(1300, 170, 32767);
	CHECK(logged("CUT at the limit") && !motor_is_on() && played_on == 1, "cut after a second, though Darwin goes on: %s", log_text);
	over();
}

static void
end_while_on(void)
{
	serving();
	darwin_plays(200, 170, 32767);
	CHECK(motor_is_on(), "vibrating");
	over();
	usleep(50000);
	CHECK(!motor_is_on(), "and nothing starts it again");
}

static void
a_short(void)
{
	serving();
	short_circuit = true;
	darwin_plays(10, 230, 32767);
	WAIT_FOR(haptics_gone, 2000);
	CHECK(logged("SHORT CIRCUIT") && haptics_gone == 1 && !motor_is_on() && !(cfg_model.reg[0x46] & 0x80), "given up on, off: %s", log_text);
	darwin_plays(10, 230, 32767);
	usleep(50000);
	CHECK(played_taps == 1, "and not played again");
	over();
}

static void
voltage_does_not_stick(void)
{
	phone(0);
	stuck_vmax = true;
	start("haptic=5");
	WAIT_FOR(logged("haptic: done"), 5000);
	CHECK(logged("did not read back as written") && played_taps + played_on == 0 && haptics_published == 0, "%s", log_text);
	CHECK(!(cfg_model.reg[0x46] & 0x80), "switched off");
	never();
}

/* play that does not clear: the module's enable takes the motor off */
static void
play_does_not_stop(void)
{
	serving();
	play_sticks = true;
	darwin_plays(200, 170, 32767);
	WAIT_FOR(haptics_gone, 2000);
	CHECK(haptics_gone == 1 && !motor_is_on() && !(cfg_model.reg[0x46] & 0x80), "off by its enable: %s", log_text);
	never();
}

static void
hot_pmic(void)
{
	serving();
	spmi_set(&alarm_model, 0x08, 0x20);
	darwin_plays(200, 170, 32767);
	WAIT_FOR(haptics_gone, 2000);
	CHECK(logged("the PMIC is hot") && !motor_is_on(), "%s", log_text);
	never();
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "look_only", look_only }, { "another_module", another_module }, { "not_ours", not_ours }, { "set_up_only", set_up_only },
	{ "tested", tested }, { "darwin_taps", darwin_taps }, { "asked_stronger", asked_stronger }, { "darwin_vibrates", darwin_vibrates }, { "too_long", too_long },
	{ "end_while_on", end_while_on }, { "a_short", a_short }, { "voltage_does_not_stick", voltage_does_not_stick },
	{ "play_does_not_stop", play_does_not_stop }, { "hot_pmic", hot_pmic },
};

int
main(int argc, char **argv)
{
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (!strcmp(argv[1], scenarios[i].name)) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 1;
			}
			scenarios[i].run();
			fprintf(stderr, "%s %s\n", failures ? "FAILED" : "ok", scenarios[i].name);
			return failures != 0;
		}
	}
	return argc >= 2;
}
