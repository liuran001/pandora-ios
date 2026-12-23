/*
 * The doorbells' interrupt (drivers/board/ipcc_irq.c) and the sleep until an interrupt (irq_wait.c), compiled as they are,
 * against a model of IPCC: a ring of an enabled signal is pending until it is cleared, the first pending one is named, and the
 * line is a level that calls the handler for as long as it is up and not masked. No register is touched for real.
 *
 *   ipcc_irq_test SCENARIO         one scenario a process: the code keeps its state in statics
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define HAKIOS_MMIO_TEST 1
#undef ml_get_interrupts_enabled
#define ml_get_interrupts_enabled() interrupts_on
static bool interrupts_on = true;

#include "board/irq_wait.c"
#include "board/ipcc_irq.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the block and its line ------------------------------------------------------------------------------- */

static pthread_mutex_t model = PTHREAD_MUTEX_INITIALIZER;
static uint32_t enabled[16], enabled_count, pending[64], pending_count;
static unsigned maps, attaches, routes, writes;
static bool masked = true, dead, stuck, refuse;
static void (*handler)(void *context, uint32_t intid);

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size) { maps++; CHECK(size == 0x1000, "%lu", (unsigned long)size); return phys; }

static bool
is_enabled(uint32_t id)
{
	for (unsigned i = 0; i < enabled_count; i++) {
		if (enabled[i] == id) {
			return true;
		}
	}
	return false;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	CHECK(address == 0x01106010, "%#lx read", (unsigned long)address);
	return pending_count != 0 ? pending[0] : 0xffffffffu;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	writes++;
	if (address == 0x01106014) {
		if (!is_enabled(value)) {
			enabled[enabled_count++] = value;
		}
	} else if (address == 0x0110601c) {
		for (unsigned i = 0; i < pending_count && !stuck; i++) {
			if (pending[i] == value) {
				memmove(&pending[i], &pending[i + 1], (pending_count - i - 1) * sizeof(pending[0]));
				pending_count--;
				break;
			}
		}
	} else {
		CHECK(false, "%#lx written", (unsigned long)address);
	}
}

/* the line as the interrupt controller has it: the handler while it is up (with the model's lock held) */
static void
line(void)
{
	while (pending_count != 0 && !masked && !dead && handler != NULL) {
		handler(NULL, 278);
	}
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*to)(void *context, uint32_t intid), void *context)
{
	CHECK(intid == 278 && !edge && context == NULL, "%u", intid);
	if (refuse) {
		return 6;
	}
	pthread_mutex_lock(&model);
	attaches++;
	handler = to;
	masked = false;
	line();
	pthread_mutex_unlock(&model);
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid __unused) { masked = true; }
void gic_v3_spi_route_boot(uint32_t intid) { CHECK(intid == 278 && attaches == 1, "%u", intid); routes++; }
bool hakios_board_has(uint32_t feature) { return feature == HAKIOS_HAS_MODEM_SM8850; }
void hakios_mpss_note(const char *text __unused) { }

static void
ring(uint32_t client, uint32_t signal)
{
	uint32_t id = client << 16 | signal;
	bool there = false;

	pthread_mutex_lock(&model);
	for (unsigned i = 0; i < pending_count; i++) {
		there = there || pending[i] == id;
	}
	if (is_enabled(id) && !there) {
		pending[pending_count++] = id;
	}
	line();
	pthread_mutex_unlock(&model);
}

/* ---- the driver's side --------------------------------------------------------------------------------------- */

static struct hakios_ipcc_client dsp = { .irq = { .name = "the DSP" }, .client = 3, .signals = 5 };
static struct hakios_ipcc_client modem = { .irq = { .name = "the modem" }, .client = 2, .signals = 5 };
static volatile bool work_there;
static bool has_work(void) { return work_there; }

static uint32_t
waited(struct hakios_ipcc_client *client, uint32_t ms)
{
	uint64_t began = mach_absolute_time();

	hakios_irq_wait(&client->irq, ms, has_work);
	return irq_ms_since(began);
}

static struct { uint32_t client, signal, after_ms; } later;
static void *
rings_later(void *parameter __unused)
{
	usleep(later.after_ms * 1000);
	ring(later.client, later.signal);
	return NULL;
}

static pthread_t
ring_later(uint32_t client, uint32_t signal, uint32_t after_ms)
{
	pthread_t thread;

	later.client = client;
	later.signal = signal;
	later.after_ms = after_ms;
	pthread_create(&thread, NULL, rings_later, NULL);
	return thread;
}

/* ---- scenarios ----------------------------------------------------------------------------------------------- */

static void
off(void)
{
	CHECK(!hakios_ipcc_listen(&dsp), "without the boot-arg there is no interrupt");
	boot_args = "irq_ipcc=0";
	CHECK(!hakios_ipcc_listen(&dsp) && !hakios_ipcc_line_live() && !hakios_irq_live(&dsp.irq), "nor with irq_ipcc=0");
	hakios_irq_kick(&dsp.irq);
	hakios_irq_looked(&dsp.irq);
	CHECK(maps == 0 && attaches == 0 && writes == 0 && dsp.irq.turn == 0 && dsp.irq.n.by_poll == 0, "and nothing was touched");
}

static void
wakes(void)
{
	pthread_t thread;
	uint32_t ms;

	boot_args = "irq_ipcc=1 irq_slow_ms=1000";
	CHECK(hakios_ipcc_listen(&dsp) && routes == 1, "listened for");
	thread = ring_later(3, 0, 30);
	ms = waited(&dsp, 0);
	pthread_join(thread, NULL);
	CHECK(ms >= 20 && ms < 700, "woken by the ring, not by the slow look: %u ms", ms);
	CHECK(dsp.rung[0] == 1 && dsp.irq.n.by_ring == 1 && dsp.irq.n.by_slow == 0 && pending_count == 0, "counted and cleared");
	ring(3, 2);                                     /* (between two waits) */
	ms = waited(&dsp, 0);
	CHECK(ms < 500 && dsp.rung[2] == 1 && dsp.irq.n.by_ring == 2, "a ring between two waits is not lost: %u ms", ms);
	hakios_irq_kick(&dsp.irq);
	ms = waited(&dsp, 0);
	CHECK(ms < 500 && dsp.irq.n.by_kick == 1, "a kick wakes too: %u ms", ms);
	ms = waited(&dsp, 1);
	CHECK(ms < 500 && dsp.irq.n.by_poll == 1, "a short look is short: %u ms", ms);
}

/* what the boot loader left ringing, and a client nobody listens for: cleared, or the level would never fall */
static void
nobodys(void)
{
	boot_args = "irq_ipcc=1 irq_slow_ms=20";
	enabled[enabled_count++] = 13 << 16;
	pending[pending_count++] = 13 << 16;
	CHECK(hakios_ipcc_listen(&dsp), "listened for");
	CHECK(pending_count == 0 && ipcc_others == 1 && ipcc_other_last == 13u << 16, "heard at the attach, cleared");
	ring(13, 0);
	CHECK(pending_count == 0 && ipcc_others == 2 && dsp.irq.n.rings == 0 && hakios_irq_live(&dsp.irq), "and later");
}

static void
two(void)
{
	boot_args = "irq_ipcc=1 irq_slow_ms=20";
	CHECK(hakios_ipcc_listen(&dsp) && hakios_ipcc_listen(&modem) && hakios_ipcc_listen(&modem), "both (one of them twice)");
	CHECK(attaches == 1 && maps == 1, "one line: %u", attaches);
	ring(2, 0);
	ring(2, 2);
	CHECK(modem.irq.n.rings == 2 && dsp.irq.n.rings == 0 && modem.rung[0] == 1 && modem.rung[2] == 1, "each its own");
}

/* the interrupt does not come: the slow look finds the work, and after three of them the driver looks as before */
static void
missed(void)
{
	boot_args = "irq_ipcc=1 irq_slow_ms=10";
	CHECK(hakios_ipcc_listen(&dsp) && hakios_ipcc_listen(&modem), "listened for");
	for (unsigned i = 0; i < 20; i++) {
		(void)waited(&dsp, 0);
	}
	CHECK(hakios_irq_live(&dsp.irq) && dsp.irq.n.by_slow == 20 && dsp.irq.n.misses == 0, "silence is no miss");
	work_there = true;
	(void)waited(&dsp, 0);
	(void)waited(&dsp, 0);
	ring(3, 0);
	(void)waited(&dsp, 0);
	(void)waited(&dsp, 0);
	(void)waited(&dsp, 0);
	CHECK(hakios_irq_live(&dsp.irq) && dsp.irq.n.misses == 4, "a ring between forgives: %u", dsp.irq.n.misses);
	hakios_irq_kick(&dsp.irq);
	(void)waited(&dsp, 0);
	CHECK(hakios_irq_live(&dsp.irq) && dsp.irq.n.by_kick == 1, "a kick of ours is no proof of the interrupt");
	(void)waited(&dsp, 0);
	CHECK(!hakios_irq_live(&dsp.irq) && hakios_irq_live(&modem.irq), "three: this one falls back, the other does not");
	CHECK(strstr(log_text, "the DSP: BACK TO LOOKING") != NULL, "and says so");
	hakios_irq_looked(&dsp.irq);
	CHECK(dsp.irq.n.by_poll == 1, "its looks are counted from then on");
}

static void
storm(void)
{
	boot_args = "irq_ipcc=1 irq_slow_ms=1000";
	CHECK(hakios_ipcc_listen(&dsp) && hakios_ipcc_listen(&modem), "listened for");
	stuck = true;
	ring(3, 0);
	CHECK(masked && ipcc_entries == 2001, "masked after %u", ipcc_entries);
	CHECK(!hakios_ipcc_line_live() && !hakios_irq_live(&dsp.irq) && !hakios_irq_live(&modem.irq), "all fall back");
	CHECK(waited(&dsp, 0) < 500, "a sleeper is woken by it");
	CHECK(strstr(log_text, "a storm") != NULL, "and says why");
	CHECK(!hakios_ipcc_listen(&dsp) && attaches == 1, "not taken up again");
}

static void
refused(void)
{
	boot_args = "irq_ipcc=1";
	refuse = true;
	CHECK(!hakios_ipcc_listen(&dsp) && !hakios_ipcc_listen(&modem) && writes == 0, "looked for as before");
}

static void
mailbox(void)
{
	pthread_t thread;
	uint64_t began;

	boot_args = "irq_ipcc=1";
	CHECK(hakios_ipcc_listen(&dsp), "listened for");
	(void)hakios_ipcc_aop_wait(1);
	CHECK(is_enabled(0), "the always-on processor's signal is listened for");
	thread = ring_later(0, 0, 10);
	began = mach_absolute_time();
	CHECK(hakios_ipcc_aop_wait(5000), "asleep until it rings");
	CHECK(irq_ms_since(began) < 45 || ipcc_aop.irq.n.by_ring == 1, "%u ms", irq_ms_since(began));
	pthread_join(thread, NULL);
	interrupts_on = false;
	CHECK(!hakios_ipcc_aop_wait(5), "not with interrupts off");
}

static void
told(void)
{
	char text[1200];
	struct hakios_irq_counts n = { 25, 20, 1, 4, 0, 0 };

	(void)irq_rates(text, sizeof(text), &n, 10000);
	CHECK(strcmp(text, "2.5 rings, 2.5 wakes a second (2.0 rung, 0.1 ours, 0.4 slow looks, 0.0 short looks)") == 0, "%s", text);
	boot_args = "irq_ipcc=1 irq_slow_ms=5";
	CHECK(hakios_ipcc_listen(&dsp), "listened for");
	irq_next_line = 1;                              /* (as if the ten seconds had gone by) */
	(void)waited(&dsp, 0);
	CHECK(strstr(log_text, "irq: the DSP: ") != NULL && irq_next_line > mach_absolute_time(), "the line, and when the next is due");
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "off", off }, { "wakes", wakes }, { "nobodys", nobodys }, { "two", two }, { "missed", missed }, { "storm", storm },
	{ "refused", refused }, { "mailbox", mailbox }, { "told", told },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return 2;
}
