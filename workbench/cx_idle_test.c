/*
 * The vote on CX given back after the modem's start (drivers/board/cx_idle.h, a part of sm8850_dsp.c), compiled as it is into a host
 * program with a model of RPMh: the rails' lists, what is voted, and an arbiter that may refuse. What is tested is the order: down
 * only after HANDOVER and never while a start is under way, up before the next start, never under what is needed, the old level
 * after a refusal.
 *
 *   cx_idle_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- sm8850_dsp.c's, as far as cx_idle.h knows them ------------------------------------------------------------ */

#define ITEM_SMP2P_MPSS         435
#define SMP2P_MAGIC             0x504d5324
struct smp2p { uint32_t magic, state; };

static volatile bool mpss_tz_over;
static volatile int hakios_mpss_state;
static volatile struct smp2p modem;
static volatile bool item_there;
static uint32_t cx_list[16] = { 0, 16, 48, 56, 64, 80, 128, 192, 256, 320, 336, 384, 416 };
static volatile uint32_t cx_now = 384, mss_now = 320;
static volatile unsigned votes, refuse, lowest = 9999;

#define tell(...) do { char line[300]; snprintf(line, sizeof(line), __VA_ARGS__); printf("%s", line); said(line); } while (0)
static char all[4000];
static void said(const char *line) { strncat(all, line, sizeof(all) - strlen(all) - 1); }

static bool
option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

static void sleep_ms(uint32_t ms) { usleep(ms * 10); }          /* (a hundred times faster) */
static uint32_t mpss_item(uint32_t item, uint32_t *size) { *size = sizeof(modem); return item == ITEM_SMP2P_MPSS && item_there ? 8 : 0; }
static bool smem_peek(uint64_t at __unused, void *to, uint32_t size) { memcpy(to, (const void *)&modem, size); return true; }
static uint32_t dsp_state(const struct smp2p *w) { return w->state; }

static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	CHECK(strcmp(name, "cx.lvl") == 0, "%s", name);
	for (int i = 0; i < 16; i++) {
		if (i > 0 && cx_list[i] == 0) {
			break;
		}
		if (cx_list[i] >= level) {
			*address = 0x30080;
			return i;
		}
	}
	return -1;
}

static bool
rails_named2(const char *one, uint32_t level_one, const char *other, uint32_t level_other)
{
	uint32_t address;
	int at = rail_position(one, level_one, &address);

	CHECK(strcmp(other, "mss.lvl") == 0 && at >= 0 && level_one != 0 && level_other != 0, "never 0, and in the list: %u %u", level_one, level_other);
	votes++;
	if (refuse != 0) {
		refuse--;
		return false;
	}
	cx_now = cx_list[at];
	mss_now = level_other;
	lowest = MIN(lowest, cx_now);
	return true;
}

#include "board/cx_idle.h"

static void
begin(const char *args)
{
	boot_args = args;
	modem.magic = SMP2P_MAGIC;
	modem_rails_voted(384, 320);
}

static bool
soon_cx(uint32_t level)
{
	for (int i = 0; i < 1000 && cx_now != level; i++) {
		usleep(1000);
	}
	return cx_now == level;
}

/* ---- scenarios ---------------------------------------------------------------------------------------------------- */

static void
off(void)
{
	begin("mpss=1");
	modem.state = 6;
	item_there = mpss_tz_over = true;
	hakios_mpss_state = 1;
	usleep(50000);
	CHECK(votes == 0 && all[0] == 0, "nothing without cx_idle=1: %s", all);
	CHECK(modem_rails_up() && votes == 0, "and a restart votes nothing: it is still voted");
	modem_rails_started();
}

/* each of what must be there, one after the other: HANDOVER alone brings it down, by one vote */
static void
after_handover(void)
{
	begin("cx_idle=1");
	usleep(30000);
	item_there = true;
	modem.state = 2;                /* READY */
	mpss_tz_over = true;
	hakios_mpss_state = 1;
	usleep(30000);
	CHECK(votes == 0, "READY is not enough");
	modem.state = 7;                /* and FATAL */
	usleep(30000);
	CHECK(votes == 0, "not a modem that failed");
	hakios_mpss_state = 0;
	modem.state = 6;
	usleep(30000);
	CHECK(votes == 0, "not before mpss_body() took it for up");
	mpss_tz_over = false;
	hakios_mpss_state = 1;
	usleep(30000);
	CHECK(votes == 0, "not while TrustZone's part of a start goes on");
	mpss_tz_over = true;
	CHECK(soon_cx(320) && mss_now == 16, "one above nom (256) in this list: %u %u", cx_now, mss_now);
	usleep(100000);
	CHECK(votes == 1, "once: %u", votes);
	CHECK(strstr(all, "cx: RPMh has done it: cx.lvl 384 -> 320, mss.lvl 320 -> 16") != NULL, "%s", all);
}

static void
up_before_a_restart(void)
{
	begin("cx_idle=1");
	item_there = mpss_tz_over = true;
	modem.state = 6;
	hakios_mpss_state = 1;
	CHECK(soon_cx(320), "down");
	/* it crashes; its old word may still say HANDOVER */
	CHECK(modem_rails_up() && cx_now == 384 && mss_now == 320, "up: %u %u", cx_now, mss_now);
	usleep(200000);
	CHECK(cx_now == 384 && votes == 2, "it stays up while the start goes on: %u, %u votes", cx_now, votes);
	modem.state = 0;
	modem_rails_started();
	usleep(200000);
	CHECK(cx_now == 384, "until the new one says HANDOVER");
	modem.state = 6;
	CHECK(soon_cx(320) && votes == 3, "then down again: %u", votes);
	/* and a restart that RPMh does not give the votes for */
	refuse = 1;
	CHECK(!modem_rails_up(), "the caller must not start it");
}

static void
refused(void)
{
	refuse = 1;
	begin("cx_idle=1");
	item_there = mpss_tz_over = true;
	modem.state = 6;
	hakios_mpss_state = 1;
	usleep(200000);
	CHECK(votes == 2 && cx_now == 384 && mss_now == 320, "the old levels, and no second try: %u votes, %u", votes, cx_now);
	CHECK(strstr(all, "DID NOT SAY DONE") != NULL && strstr(all, "done; not tried again") != NULL, "%s", all);
	CHECK(modem_rails_up(), "a restart finds them voted");
}

/* the level, from lists of other kinds */
static void
levels(void)
{
	static const struct { uint32_t list[16], gives; } t[] = {
		{ { 0, 16, 64, 128, 256, 288, 320, 384 }, 288 }, { { 0, 64, 128, 256, 384, 416 }, 0 }, { { 0, 64, 128, 256 }, 0 },
		{ { 0, 64, 128, 192, 320, 336, 384 }, 336 }, { { 0, 64, 128, 192 }, 0 }, { { 0 }, 0 }, { { 0, 64, 256, 272, 384 }, 272 },
	};

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		uint32_t level, address = 0;
		int at;

		memcpy(cx_list, t[i].list, sizeof(cx_list));
		level = cx_idle_level(384);
		at = level ? rail_position("cx.lvl", level, &address) : 0;
		CHECK(cx_list[at] == t[i].gives && (level == 0 || level == cx_list[at]), "list %u: %u -> %u, not %u", i, level, cx_list[at], t[i].gives);
	}
	memcpy(cx_list, t[0].list, sizeof(cx_list));
	CHECK(cx_idle_level(256) == 0 && cx_idle_level(0) == 0 && cx_idle_level(288) == 0, "nothing to be won");
	memcpy(cx_list, t[1].list, sizeof(cx_list));
	begin("cx_idle=1");
	item_there = mpss_tz_over = true;
	modem.state = 6;
	hakios_mpss_state = 1;
	usleep(100000);
	CHECK(votes == 0 && strstr(all, "cx.lvl stays at 384") != NULL, "said, nothing voted: %s", all);
}

static void
mss_stays(void)
{
	begin("cx_idle=1 cx_idle_mss=0");
	item_there = mpss_tz_over = true;
	modem.state = 6;
	hakios_mpss_state = 1;
	CHECK(soon_cx(320) && mss_now == 320, "%u", mss_now);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenario[] = {
		{ "off", off }, { "after_handover", after_handover }, { "up_before_a_restart", up_before_a_restart }, { "refused", refused },
		{ "levels", levels }, { "mss_stays", mss_stays },
	};

	for (unsigned i = 0; i < sizeof(scenario) / sizeof(scenario[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenario[i].name);
		} else if (strcmp(argv[1], scenario[i].name) == 0) {
			scenario[i].run();
			CHECK(lowest >= 257, "never under what is needed: %u", lowest);
			printf("%s: %s\n", scenario[i].name, failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc >= 2;
}
