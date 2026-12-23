/*
 * The Wi-Fi's MSIs as an interrupt (drivers/board/pcie_msi.c with irq_wait.c) and the rings that send them (PeachCe.c, PeachSrng.c,
 * PeachHtt.c), compiled as they are. The controller is a model: an MSI to the receiver's address sets its bit if that vector is
 * enabled; the line is up while an unmasked bit is and PARF lets it through; the handler is called for as long as it is up.
 *
 *   pcie_msi_test SCENARIO         one scenario a process: the code keeps its state in statics
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define HAKIOS_MMIO_TEST 1

#include "board/irq_wait.c"
#include "board/pcie_msi.c"
#undef rd
#undef wr
#include "board/PeachCe.c"
#undef CTRY
#define u32 srng_u32
#define barrier srng_barrier
#define invalid srng_invalid
#define rd srng_rd
#define wr srng_wr
#define distance srng_distance
#include "board/PeachSrng.c"
#undef u32
#undef barrier
#undef invalid
#undef rd
#undef wr

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

void hakios_mpss_note(const char *text __unused) { }
int peach_htt_setup_ring(PeachHtt *h __unused, const PeachHttRing *r __unused) { return 0; }

/* ---- the controller and its line ----------------------------------------------------------------------------- */

#define DBI     0x10000u
#define PARF    0x20000u
#define ADDRESS 0x8d808000u

static pthread_mutex_t model = PTHREAD_MUTEX_INITIALIZER;
static uint32_t lo = 0x1111, hi, enable, mask = 0xffffffffu, status, parf_mask, memory_word;
static unsigned attaches, detaches, routes, writes, calls;
static bool masked = true, stuck, refuse, gone, read_only;
static void (*handler)(void *context, uint32_t intid);

static uint32_t *
reg(vm_offset_t at)
{
	switch (at) {
	case DBI + 0x820: return &lo;
	case DBI + 0x824: return &hi;
	case DBI + 0x828: return &enable;
	case DBI + 0x82c: return &mask;
	case DBI + 0x830: return &status;
	case PARF + 0x22c: return &parf_mask;
	}
	CHECK(false, "%#lx touched", (unsigned long)at);
	abort();
}

static void
line(void)
{
	while (handler != NULL && !masked && (stuck || ((status & enable & ~mask) != 0 && (parf_mask & 1u << 23)))) {
		calls++;
		handler(NULL, 173);
	}
}

uint32_t hakios_test_rd(vm_offset_t at) { return gone ? 0xffffffffu : *reg(at); }
void
hakios_test_wr(vm_offset_t at, uint32_t value)
{
	writes++;
	if (at == DBI + 0x830) {
		status &= ~value;
	} else if (!(read_only && at == DBI + 0x820)) {
		*reg(at) = value;
	}
}

static void
msi_from_radio(uint32_t address, uint32_t data)
{
	pthread_mutex_lock(&model);
	if (address == lo && hi == 0 && (enable & 1u << data)) {
		status |= 1u << data;
	} else {
		memory_word++;
	}
	line();
	pthread_mutex_unlock(&model);
}

/* (what the unmasking lets through comes at once, as on the phone) */
static void
rearm(void)
{
	pthread_mutex_lock(&model);
	hakios_pcie_msi_rearm();
	line();
	pthread_mutex_unlock(&model);
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*to)(void *context, uint32_t intid), void *context)
{
	CHECK(intid == 173 && !edge && context == NULL, "%u", intid);
	if (refuse) {
		return 6;
	}
	attaches++;
	handler = to;
	masked = false;
	line();
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid) { CHECK(intid == 173, "%u", intid); masked = true; }
void gic_v3_spi_detach(uint32_t intid) { CHECK(intid == 173, "%u", intid); masked = true; handler = NULL; detaches++; }
void gic_v3_spi_route_boot(uint32_t intid) { CHECK(intid == 173, "%u", intid); routes++; }

static struct hakios_pcie_msi radio = { .irq = { .name = "Wi-Fi" } };

static bool listen_to(void) { return hakios_pcie_msi_listen(DBI, PARF, ADDRESS, &radio); }
static uint32_t
waited(void)
{
	uint64_t began = mach_absolute_time();

	hakios_irq_wait(&radio.irq, 0, NULL);
	return irq_ms_since(began);
}
static void *
rings_later(void *parameter)
{
	usleep(30000);
	msi_from_radio(ADDRESS, (uint32_t)(uintptr_t)parameter);
	return NULL;
}

/* ---- the receiver -------------------------------------------------------------------------------------------- */

static void
wakes(void)
{
	pthread_t thread;
	uint32_t ms;

	boot_args = "irq_slow_ms=1000";
	msi_from_radio(ADDRESS, 4);
	CHECK(memory_word == 1 && status == 0, "before it, the MSI goes to memory");
	CHECK(listen_to() && routes == 1 && hakios_pcie_msi_listening(), "listened for");
	CHECK((parf_mask & 0x7f800000u) == 0x7f800000u, "PARF lets the lines through: %#x", parf_mask);
	rearm();
	pthread_create(&thread, NULL, rings_later, (void *)4);
	ms = waited();
	pthread_join(thread, NULL);
	CHECK(ms >= 20 && ms < 700, "woken by the MSI, not by the slow look: %u ms", ms);
	CHECK(radio.rung[4] == 1 && radio.irq.n.by_ring == 1 && status == 0 && memory_word == 1, "counted, cleared");
}

/* a busy radio interrupts once a turn: the receiver is masked until the thread is about to sleep, and nothing is lost meanwhile */
static void
once_a_turn(void)
{
	boot_args = "irq_slow_ms=1000";
	CHECK(listen_to(), "listened for");
	rearm();
	for (unsigned i = 0; i < 100; i++) {
		msi_from_radio(ADDRESS, 4);
	}
	msi_from_radio(ADDRESS, 3);
	CHECK(calls == 1 && radio.irq.n.rings == 1, "one interrupt for 101 MSIs: %u", calls);
	(void)waited();
	rearm();
	CHECK(calls == 2 && radio.rung[3] == 1 && radio.rung[4] == 2 && waited() < 500, "what came meanwhile rings at once");
	rearm();
	CHECK(calls == 2, "and then there is silence");
}

static void
refusals(void)
{
	gone = true;
	CHECK(!listen_to() && writes == 0, "a controller that is not there is not written to");
	gone = false;
	mask = 0;
	enable = 2;
	CHECK(!listen_to() && writes == 0, "nor one somebody listens to");
	mask = 0xffffffffu;
	enable = 0;
	CHECK(!hakios_pcie_msi_listen(DBI, PARF, 0, &radio) && !hakios_pcie_msi_listen(0, PARF, ADDRESS, &radio) && writes == 0, "nor");
	read_only = true;
	CHECK(!listen_to() && lo == 0x1111 && enable == 0 && parf_mask == 0 && mask == 0xffffffffu, "put back when it does not keep it");
	read_only = false;
	refuse = true;
	CHECK(!listen_to() && lo == 0x1111 && enable == 0 && parf_mask == 0, "and when there is no interrupt");
	CHECK(!hakios_irq_live(&radio.irq) && !hakios_pcie_msi_listening(), "all as before");
}

/* left before the controller is reset, listened to again when the firmware runs again */
static void
again(void)
{
	boot_args = "irq_slow_ms=20";
	hakios_pcie_msi_leave();
	CHECK(writes == 0 && detaches == 0, "nothing to leave");
	CHECK(listen_to() && !listen_to(), "once");
	hakios_pcie_msi_leave();
	hakios_pcie_msi_leave();
	CHECK(lo == 0x1111 && hi == 0 && enable == 0 && mask == 0xffffffffu && parf_mask == 0 && detaches == 1, "as found");
	writes = 0;
	rearm();
	CHECK(writes == 0 && !hakios_irq_live(&radio.irq), "nothing touches the controller now");
	lo = 0;
	CHECK(listen_to() && hakios_irq_live(&radio.irq), "again");
	rearm();
	msi_from_radio(ADDRESS, 5);
	CHECK(radio.rung[5] == 1, "and it rings");
}

static void
storm(void)
{
	boot_args = "irq_slow_ms=1000";
	CHECK(listen_to(), "listened for");
	stuck = true;
	line();
	CHECK(masked && calls == 2001 && !hakios_irq_live(&radio.irq), "masked after %u", calls);
	CHECK(waited() < 500 && strstr(log_text, "a storm") != NULL, "the sleeper is woken, and it says why");
	hakios_pcie_msi_leave();
	CHECK(lo == 0x1111 && radio.irq.why != NULL, "left; the reason stays, so that it is not begun again");
}

static void
dead(void)
{
	boot_args = "irq_slow_ms=1000";
	CHECK(listen_to(), "listened for");
	gone = stuck = true;
	line();
	CHECK(masked && calls == 1 && !hakios_irq_live(&radio.irq), "a controller without clocks: %u", calls);
}

/* the received frames' vector is dead while the sent ones' rings: found out all the same */
static void
one_is_deaf(void)
{
	bool work[HAKIOS_PCIE_MSIS] = { [4] = true };

	boot_args = "irq_slow_ms=5";
	CHECK(listen_to(), "listened for");
	for (unsigned i = 0; i < 2; i++) {
		CHECK(hakios_pcie_msi_missed(&radio, work), "work");
		rearm();
		msi_from_radio(ADDRESS, 5);
	}
	rearm();
	msi_from_radio(ADDRESS, 4);
	CHECK(hakios_pcie_msi_missed(&radio, work) && hakios_pcie_msi_missed(&radio, work), "it rang between");
	CHECK(hakios_irq_live(&radio.irq), "forgiven");
	rearm();
	msi_from_radio(ADDRESS, 5);
	CHECK(hakios_pcie_msi_missed(&radio, work) && !hakios_irq_live(&radio.irq), "three running: back to looking");
	work[4] = false;
	CHECK(!hakios_pcie_msi_missed(&radio, work), "no work");
}

/* ---- the rings ------------------------------------------------------------------------------------------------ */

static struct { uint32_t at, value; } wrote[4096];
static unsigned wrote_count;
static int ring_wr(void *c __unused, uint32_t at, uint32_t v) { wrote[wrote_count].at = at; wrote[wrote_count++].value = v; return 0; }
static int
ring_rd(void *c __unused, uint32_t at, uint32_t *v)
{
	*v = 0;
	for (unsigned i = 0; i < wrote_count; i++) {
		if (wrote[i].at == at) {
			*v = wrote[i].value;
		}
	}
	return 0;
}
static int ring_health(void *c __unused) { return 0; }
static void ring_barrier(void *c __unused) { }
static void ring_receive(void *c __unused, unsigned pipe __unused, const void *p __unused, size_t n __unused) { }
static bool
written(uint32_t at)
{
	for (unsigned i = 0; i < wrote_count; i++) {
		if (wrote[i].at == at) {
			return true;
		}
	}
	return false;
}
static uint32_t now_at(uint32_t at) { uint32_t v; (void)ring_rd(NULL, at, &v); return v; }

static const struct { unsigned kind; uint32_t base, vector, thresholds; } host_rings[] = {
	{ PeachSrngReoRx, 0xa38500, 4, 62u << 16 | 512 }, { PeachSrngReoException, 0xa388c0, 6, 32u << 16 | 8 },
	{ PeachSrngWbmCompletion, 0xa34f70, 6, 32u << 16 | 8 }, { PeachSrngTxCompletion, 0xa34e08, 5, 125u << 16 | 1024 },
};

static void
rings(void)
{
	static PeachSrng ring;
	static PeachCe ce;
	const PeachSrngOps ops = { NULL, ring_rd, ring_wr, ring_health, ring_barrier };
	const PeachCeOps ce_ops = { NULL, ring_rd, ring_wr, ring_barrier, ring_receive, NULL };
	void *memory = aligned_alloc(4096, PEACH_CE_DMA_BYTES);
	PeachMhiDma dma = { memory, 0x8e000000u, PEACH_CE_DMA_BYTES };

	for (unsigned on = 0; on < 2; on++) {
		peach_msi_address = on ? ADDRESS : 0;
		for (unsigned i = 0; i < sizeof(host_rings) / sizeof(host_rings[0]); i++) {
			const uint32_t base = host_rings[i].base;

			wrote_count = 0;
			CHECK(peach_srng_prepare(&ring, host_rings[i].kind, 512, dma, &ops) == 0 && peach_srng_start_host(&ring) == 0, "%u", i);
			CHECK(written(base + 0x48) == on && written(base + 0x50) == on, "ring %u", i);
			CHECK(now_at(base + 0x4c) == (on ? 0x100 : 0), "ring %u: %#x", i, now_at(base + 0x4c));
			CHECK(now_at(base + 0x24) == (on ? host_rings[i].thresholds : 0), "ring %u: %#x", i, now_at(base + 0x24));
			CHECK(!on || (now_at(base + 0x48) == ADDRESS && now_at(base + 0x50) == host_rings[i].vector), "ring %u", i);
			CHECK(!peach_srng_waiting(&ring), "empty");
			*(uint32_t *)ring.head.bytes = 8;
			CHECK(peach_srng_waiting(&ring), "one entry");
		}
		wrote_count = 0;
		CHECK(peach_srng_prepare(&ring, PeachSrngTclTx, 512, dma, &ops) == 0 && peach_srng_start_host(&ring) == 0, "TCL");
		CHECK(!written(0xa44918 + 0x48) && now_at(0xa44918 + 0x4c) == 0 && !peach_srng_waiting(&ring), "a ring we fill has none");
		wrote_count = 0;
		CHECK(peach_ce_prepare(&ce, dma, &ce_ops) == 0 && peach_ce_start(&ce) == 0, "the copy engine");
		for (unsigned i = 0; i < PEACH_CE_CHANNELS; i++) {
			const uint32_t base = 0x1b80000 + i * 0x2000 + (ce.channel[i].receive ? 0x1000 : 0), said = base + 0x58;

			CHECK(!written(base + 0x48) && now_at(base + 0x4c) == 0, "channel %u", i);
			CHECK(written(said + 0x48) == (on && ce.channel[i].receive), "channel %u", i);
			CHECK(!on || !ce.channel[i].receive || (now_at(said + 0x48) == ADDRESS && now_at(said + 0x4c) == 0x100 &&
			    now_at(said + 0x50) == 3 && now_at(said + 0x24) == (512u << 16 | 4)), "channel %u", i);
		}
		CHECK(!peach_ce_waiting(&ce), "no message");
		*(uint32_t *)ce.channel[2].status.pointer.bytes = 4;
		CHECK(peach_ce_waiting(&ce), "a message");
	}
	free(memory);
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "wakes", wakes }, { "once_a_turn", once_a_turn }, { "refusals", refusals }, { "again", again }, { "storm", storm },
	{ "dead", dead }, { "one_is_deaf", one_is_deaf }, { "rings", rings },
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
