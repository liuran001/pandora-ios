/*
 * The modem off and on again (drivers/board/mpss_power.h, a part of sm8850_dsp.c), compiled as it is into a host program with
 * the few things of that file it uses stood in for: TrustZone's answers, the mailbox, the shared memory. What is tested is
 * mostly what must NOT happen: the modem's memory written while TrustZone has not taken it from the modem.
 *
 *   mpss_power_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- sm8850_dsp.c's, as far as mpss_power.h knows them ------------------------------------------------------- */

#define SCM_PAS_SHUTDOWN        6
#define SCM_ONE_VALUE           1
#define MPSS_PAS                4
#define MPSS_DTB_PAS            0x26
#define LOCK_OWNER              0
#define ITEM_MPSS_CRASH         421
#define ITEM_SMP2P_MPSS         435
#define ITEM_SMP2P_MPSS_OURS    428
#define ITEM_GLINK_DESCRIPTOR   478
#define SMP2P_MAGIC             0x504d5324
#define SMP2P_AT_VALUE(i)       (20 + 20 * (i) + 16)
struct smp2p {
	uint32_t magic, version;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct { char name[16]; uint32_t value; } entry[16];
};
struct mdt_image { uint32_t pas; };
static struct mdt_image mpss_image = { MPSS_PAS }, mpss_dtb_image = { MPSS_DTB_PAS };
static struct { uint32_t *base; } smem_lock;
static uint32_t lock_owner, modem_watch_turn;
static volatile bool mpss_tz_over;
static char last_write[8] = "";

static uint8_t memory[4096];                    /* theirs at 0x100, ours at 0x300, the crash words at 0x500, GLINK's marks at 0x600 */
static char order[600];
static uint64_t clock_us;
static int32_t refusal[128];                     /* what TrustZone returns, call by call (0 beyond) */
static unsigned scm_calls, watches, images_fail;
static bool nodtb, refuse_dtb, says_ready = true, says_fatal;

static void came(const char *what) { strncat(order, what, sizeof(order) - strlen(order) - 1); strncat(order, " ", sizeof(order) - strlen(order) - 1); }
static void need(void *b) { (void)b; }
static uint32_t rd(const uint32_t *at) { return *at; }
static void wr(uint32_t *at, uint32_t value) { *at = value; }
static void settle(void) { }
static void sleep_ms(uint32_t ms) { clock_us += ms * 1000ull; }
static uint64_t now_us(void) { return clock_us; }
static bool option(const char *name) { return nodtb && strcmp(name, "mpss_nodtb") == 0; }
#define tell(...) printf(__VA_ARGS__)
static void modem_watch_start(void) { watches++; }
static void mpss_crash_reason(const char *when) { (void)when; came("reason"); }
static uint32_t dsp_state(const struct smp2p *w) { return w->entry[0].value; }
static bool mailbox_send(const char *text) { came(strstr(text, "val: on") ? "aop-on" : "aop-off"); return true; }

static uint32_t
mpss_item(uint32_t item, uint32_t *size)
{
	*size = item == ITEM_GLINK_DESCRIPTOR ? 32 : item == ITEM_MPSS_CRASH ? 128 : sizeof(struct smp2p);
	return item == ITEM_SMP2P_MPSS ? 0x100 : item == ITEM_SMP2P_MPSS_OURS ? 0x300 + 0x100 : item == ITEM_MPSS_CRASH ? 0x700 : 0x800;
}
static bool smem_peek(uint32_t at, void *to, uint32_t size) { memcpy(to, memory + at, size); return true; }
static void smem_poke(uint32_t at, uint32_t value) { memcpy(memory + at, &value, 4); }

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t pas, uint64_t b, uint64_t c, uint64_t *answer)
{
	int32_t r = scm_calls < 128 ? refusal[scm_calls] : 0;

	(void)what; (void)arguments; (void)b; (void)c;
	scm_calls++;
	CHECK(function == SCM_PAS_SHUTDOWN, "only shutdowns are asked here");
	if (pas == MPSS_DTB_PAS && refuse_dtb) {
		r = -4;
	}
	came(pas == MPSS_PAS ? r ? "off4?" : "off4" : r ? "off26?" : "off26");
	*answer = 0;
	return r;
}

static bool
mpss_one_image(struct mdt_image *im)
{
	came(im->pas == MPSS_PAS ? "WRITE4" : "WRITE26");
	if (images_fail == im->pas) {
		return false;
	}
	if (im->pas == MPSS_PAS) {
		struct smp2p words = { .magic = SMP2P_MAGIC, .valid = 1 };

		words.entry[0].value = (says_ready ? 2 : 0) | (says_fatal ? 1 : 0);
		memcpy(memory + 0x100, &words, sizeof(words));
	}
	return true;
}

/* cx_idle.h's: the votes of a start asked for again, before anything of it; and its end */
static bool rails_refused, rails_started;
static bool modem_rails_up(void) { came(rails_refused ? "rails?" : "rails"); return !rails_refused; }
static void modem_rails_started(void) { rails_started = true; }

#include "../drivers/board/mpss_power.h"

static bool give_up;
static unsigned listened;
static void listen_(void) { listened++; }

static uint32_t
word(uint32_t at)
{
	uint32_t value;

	memcpy(&value, memory + at, 4);
	return value;
}

/* a dead modem: FATAL in its item, "stop" still in ours, its last words, GLINK's marks, the lock its own */
static void
dead(void)
{
	struct smp2p words = { .magic = SMP2P_MAGIC, .version = 0x101, .valid = 2, .flags = 3 };

	words.entry[0].value = 7;
	words.entry[1].value = 9;
	memcpy(memory + 0x100, &words, sizeof(words));
	memcpy(memory + 0x400, &words, sizeof(words));
	memset(memory + 0x700, 'x', 128);
	memset(memory + 0x800, 0x11, 32);
	smem_lock.base = &lock_owner;
	lock_owner = 2;
}

static void
off_and_on(void)
{
	dead();
	CHECK(hakios_modem_power_off() && hakios_modem_is_off(), "off");
	CHECK(lock_owner == 0, "the lock is taken from it");
	CHECK(word(0x100 + SMP2P_AT_VALUE(0)) == 0 && word(0x100 + SMP2P_AT_VALUE(1)) == 0 && word(0x400 + SMP2P_AT_VALUE(0)) == 0,
	    "both items' values are 0");
	CHECK(word(0x100) == SMP2P_MAGIC && word(0x400 + 16) == 3, "their names, magic and flags stay");
	CHECK(word(0x700) == 0 && word(0x800) == 0 && word(0x80c) == 0 && word(0x810) == 0x11111111, "its last words, GLINK's four marks");
	CHECK(hakios_modem_power_on(listen_, &give_up), "on");
	CHECK(strcmp(order, "off4 off26 aop-off rails aop-on WRITE26 WRITE4 ") == 0 && rails_started, "in order: %s", order);
	CHECK(watches == 1 && listened != 0 && mpss_tz_over && !hakios_modem_is_off(), "watched and listened to");
	/* (and not a second time over a running modem) */
	CHECK(!hakios_modem_power_on(listen_, &give_up) && strstr(strstr(order, "WRITE4") + 1, "WRITE") == NULL, "nothing written over it");
}

/* TrustZone does not shut the image, or its device tree, down: nothing is wiped, written or started */
static void
refused(bool dtb)
{
	dead();
	refuse_dtb = dtb;
	refusal[0] = dtb ? 0 : -4;
	CHECK(!hakios_modem_power_off() && !hakios_modem_is_off(), "not off");
	CHECK(lock_owner == 2 && word(0x100 + SMP2P_AT_VALUE(0)) == 7 && word(0x800) == 0x11111111, "nothing touched");
	CHECK(!hakios_modem_power_on(listen_, &give_up) && strstr(order, "WRITE") == NULL, "nothing written: %s", order);
}
static void refused_image(void) { refused(false); }
static void refused_tree(void) { refused(true); }

/* RPMh does not take the start's votes again (cx_idle=1 had given them back): the modem is not started */
static void
rails_not_voted(void)
{
	dead();
	rails_refused = true;
	CHECK(hakios_modem_power_off(), "off");
	CHECK(!hakios_modem_power_on(listen_, &give_up) && strstr(order, "WRITE") == NULL && strstr(order, "aop-on") == NULL, "%s", order);
	CHECK(!rails_started && hakios_modem_is_off(), "it stays off");
}

/* "invalid" is asked again, up to 50 times */
static void
asked_again(void)
{
	dead();
	refusal[0] = -2;
	refusal[1] = -3;
	CHECK(hakios_modem_power_off() && scm_calls == 4, "the third time: %u calls", scm_calls);
}
static void
asked_fifty_times(void)
{
	dead();
	for (unsigned i = 0; i < 128; i++) {
		refusal[i] = -2;
	}
	CHECK(!hakios_modem_power_off() && scm_calls == 100, "50 times each: %u", scm_calls);
}

/* the lock is another processor's: left alone */
static void
lock_not_its(void)
{
	dead();
	lock_owner = 5;
	CHECK(hakios_modem_power_off() && lock_owner == 5, "%u", lock_owner);
}

/* a start that fails: shut down again, nothing written after it */
static void
fails(unsigned image, bool ready, bool fatal, const char *expected)
{
	dead();
	images_fail = image;
	says_ready = ready;
	says_fatal = fatal;
	CHECK(hakios_modem_power_off(), "off");
	CHECK(!hakios_modem_power_on(listen_, &give_up), "it did not start");
	CHECK(strcmp(order, expected) == 0, "in order: %s", order);
	CHECK(hakios_modem_is_off() && mpss_tz_over, "surely off, and TrustZone free for others");
}
static void tree_refused(void) { fails(MPSS_DTB_PAS, true, false, "off4 off26 aop-off rails aop-on WRITE26 off4 off26 aop-off "); }
static void image_refused(void) { fails(MPSS_PAS, true, false, "off4 off26 aop-off rails aop-on WRITE26 WRITE4 off4 off26 aop-off "); }
static void never_ready(void) { fails(0, false, false, "off4 off26 aop-off rails aop-on WRITE26 WRITE4 off4 off26 aop-off "); }
static void fatal_at_start(void) { fails(0, true, true, "off4 off26 aop-off rails aop-on WRITE26 WRITE4 reason off4 off26 aop-off "); }

/* the run ends before it is started: nothing is written */
static void
run_ends(void)
{
	dead();
	CHECK(hakios_modem_power_off(), "off");
	give_up = true;
	CHECK(!hakios_modem_power_on(listen_, &give_up) && strstr(order, "WRITE") == NULL, "%s", order);
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "off_and_on", off_and_on }, { "refused_image", refused_image }, { "refused_tree", refused_tree }, { "asked_again", asked_again }, { "rails_not_voted", rails_not_voted },
	{ "asked_fifty_times", asked_fifty_times }, { "lock_not_its", lock_not_its }, { "tree_refused", tree_refused },
	{ "image_refused", image_refused }, { "never_ready", never_ready }, { "fatal_at_start", fatal_at_start }, { "run_ends", run_ends },
};

int
main(int argc, char **argv)
{
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
