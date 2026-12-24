/*
 * Bluetooth's interrupt (drivers/board/bt_irq.h) and the sleep until an interrupt (irq_wait.c), compiled as they are, against a model of the
 * serial engine: bytes in the receive FIFO latch a cause, and the line is up while there is one and SE_IRQ_EN lets it through.
 *
 *   bt_irq_test SCENARIO         one scenario a process: the code keeps its state in statics
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define HAKIOS_MMIO_TEST 1
#include "board/mmio.h"
#include "board/irq_wait.c"
#define SE(o) (0x1000u + (o))
#include "board/bt_irq.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static pthread_mutex_t model;           /* recursive: the handler reads and writes registers inside line() */
static uint32_t words, cause, enable = 0xf;
static unsigned touched;
static bool masked = true, refuse, dead, stuck;
static void (*handler)(void *context, uint32_t intid);

static void
line(void)
{
	while (cause != 0 && (enable & 8) && !masked && !dead && handler != NULL) {
		handler(NULL, 619);
	}
}

uint32_t
hakios_test_rd(vm_offset_t a)
{
	uint32_t v;

	pthread_mutex_lock(&model);
	touched++;
	v = a == SE(0x804) ? words : a == SE(0x640) ? cause : a == SE(0xe1c) ? enable : 0;
	pthread_mutex_unlock(&model);
	return v;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	pthread_mutex_lock(&model);
	touched++;
	CHECK(a == SE(0xe1c), "%#lx written", (unsigned long)a);
	if (!stuck || v != 0) {
		bool up = v != enable;

		enable = v;
		if (up && v != 0) {
			line();
		}
	}
	pthread_mutex_unlock(&model);
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*to)(void *, uint32_t), void *context __unused)
{
	CHECK(intid == 619 && !edge, "%u", intid);
	if (refuse) {
		return 6;
	}
	handler = to;
	masked = false;
	line();
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid) { CHECK(intid == 619, "%u", intid); masked = true; }
void gic_v3_spi_route_boot(uint32_t intid) { CHECK(intid == 619, "%u", intid); }
bool hakios_board_has(uint32_t feature) { return feature == HAKIOS_HAS_MODEM_SM8850; }
void hakios_mpss_note(const char *text __unused) { }

static void
bytes(void)
{
	pthread_mutex_lock(&model);
	words = 3;
	cause = 1u << 27;
	line();
	pthread_mutex_unlock(&model);
}
static void *
bytes_later(void *parameter __unused)
{
	usleep(30000);
	bytes();
	return NULL;
}
/* the driver's look: it takes the words and clears the cause */
static bool
look(void)
{
	bool any = words != 0;

	words = cause = 0;
	return any;
}
static uint32_t
slept(bool kept)
{
	uint64_t began = mach_absolute_time();

	CHECK(bt_irq_sleep(kept), "there is an interrupt");
	return irq_ms_since(began);
}

static void
off(void)
{
	bt_irq_start(0x01994000);
	CHECK(!bt_irq_sleep(false) && !bt_irq_on && handler == NULL && touched == 0, "nothing touched without the boot-arg");
	boot_args = "bt_irq=1";
	bt_irq_start(0x00a94000);
	CHECK(!bt_irq_sleep(false) && touched == 0, "nor on another engine");
}

static void
wakes(void)
{
	pthread_t thread;
	uint32_t ms;

	boot_args = "bt_irq=1";
	bt_irq_start(0x01994000);
	CHECK(enable == 0 && bt_irq.slow_ms == 250, "nothing gets through while nobody sleeps");
	bytes();
	CHECK(bt_irq.n.rings == 0, "bytes while the thread is awake do not interrupt");
	CHECK(slept(false) < 200 && look(), "and are seen before the sleep");
	/* (that arming rang: the next sleep ends at once, once) */
	(void)slept(false);
	pthread_create(&thread, NULL, bytes_later, NULL);
	ms = slept(false);
	pthread_join(thread, NULL);
	CHECK(ms >= 15 && ms < 200 && look(), "woken by the bytes: %u ms", ms);
	CHECK(enable == 0, "the interrupt let nothing more through");
	CHECK(slept(true) < 50, "with bytes kept there is no sleep");
	hakios_irq_kick(&bt_irq);
	CHECK(slept(false) < 200, "bluetoothd's packet wakes it");
	ms = slept(false);
	CHECK(ms >= 200 && ms < 1000 && bt_irq.n.misses == 0, "quiet: the slow look, no miss: %u ms", ms);
}

/* the line never comes: three slow looks that find bytes, and it looks as before */
static void *
silent(void *parameter __unused)
{
	for (unsigned i = 0; i < 5; i++) {
		usleep(5000);
		words = 1;
		usleep(25000);
	}
	return NULL;
}
static void
missed(void)
{
	pthread_t thread;
	unsigned sleeps = 0;

	boot_args = "bt_irq=1 irq_slow_ms=20";
	dead = true;
	bt_irq_start(0x01994000);
	CHECK(bt_irq.slow_ms == 20, "the boot-arg's slow look");
	pthread_create(&thread, NULL, silent, NULL);
	while (bt_irq_sleep(false) && sleeps++ < 1000) {
		(void)look();
	}
	pthread_join(thread, NULL);
	CHECK(!hakios_irq_live(&bt_irq) && bt_irq.n.misses == 3, "given up after three: %u in %u", bt_irq.n.misses, sleeps);
	CHECK(strstr(log_text, "Bluetooth: BACK TO LOOKING") != NULL, "and says so");
}

static void
storm(void)
{
	boot_args = "bt_irq=1";
	bt_irq_start(0x01994000);
	stuck = true;                   /* (the engine does not take the write that shuts it up) */
	enable = 8;
	bytes();
	CHECK(masked && !hakios_irq_live(&bt_irq), "a line that stays up is masked, and it looks as before");
}

static void
stops(void)
{
	unsigned before;

	boot_args = "bt_irq=1";
	bt_irq_start(0x01994000);
	bt_irq_stop();
	before = touched;
	CHECK(masked && !bt_irq_sleep(false), "masked, and nobody sleeps on it");
	handler(NULL, 619);
	CHECK(touched == before, "an interrupt after that touches nothing: the clocks may be off");
	bt_irq_stop();
}

static void
refused(void)
{
	boot_args = "bt_irq=1";
	refuse = true;
	bt_irq_start(0x01994000);
	CHECK(!bt_irq_sleep(false) && !bt_irq_on, "not attached: as before");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } all[] = { { "off", off }, { "wakes", wakes }, { "missed", missed },
		{ "storm", storm }, { "stops", stops }, { "refused", refused } };
	pthread_mutexattr_t attribute;

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
			puts(all[i].name);
		}
		return 0;
	}
	pthread_mutexattr_init(&attribute);
	pthread_mutexattr_settype(&attribute, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&model, &attribute);
	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (strcmp(argv[1], all[i].name) == 0) {
			all[i].run();
			printf("bt_irq_test %s: %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return 2;
}
