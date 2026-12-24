/*
 * The log over the USB cable (drivers/board/usb_console.c), compiled as it is, against a model of the controller (Synopsys DWC3: endpoint
 * commands, transfer blocks in memory, the event buffer) and of a computer at the other end that does what one does: resets the bus, reads the
 * descriptors, gives an address, configures, opens the port and reads.
 *
 *   usb_console_test SCENARIO    one scenario a process: the driver keeps its state in statics
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define HAKIOS_MMIO_TEST 1
#define MS(n) ((n) / 10)
#include "board/usb_console.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static pthread_mutex_t model = PTHREAD_MUTEX_INITIALIZER;
static uint32_t gcc[0x400], qusb[0x400], tcsr[0x400], m31[0x400], dwc[0x400], qs[0x400], smmu[0x400], bank[0x400];
static const struct { uint64_t base; uint32_t *words; } blocks[] = { { GCC_USB_PA, gcc }, { GCC_QUSB2_PA, qusb }, { TCSR_PA, tcsr },
	{ M31_PA, m31 }, { DWC_PA, dwc }, { QS_PA, qs }, { SMMU_PA, smmu }, { SMMU_PA + 0x100000, bank } };
#define D(o) dwc[((o) - 0xc000u) / 4]
static unsigned writes, stalls, events_in;
static bool gdsc_dead;
static struct { bool on; volatile uint32_t *trb; } xfer[NPHYS];
static uint32_t source_type, source_reading;
static bool source_on;

/* ---- the loader's log, as far as its tap goes ---- */
static char past[RING_BEFORE + 1000];
static uint32_t past_len;
static void (*the_tap)(char);
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static void
put(const char *s)
{
	pthread_mutex_lock(&log_lock);
	for (; *s != 0; s++) {
		past[past_len++ % sizeof(past)] = *s;
		if (the_tap != NULL) {
			the_tap(*s);
		}
	}
	pthread_mutex_unlock(&log_lock);
}
void
loader_log_tap_install(void (*tap)(char), uint32_t before)
{
	pthread_mutex_lock(&log_lock);
	the_tap = tap;
	for (uint32_t n = tap == NULL ? 0 : before < past_len ? before : past_len; n != 0; n--) {
		tap(past[(past_len - n) % sizeof(past)]);
	}
	pthread_mutex_unlock(&log_lock);
}
bool
hakios_usb_source(uint32_t *type, uint32_t *reading)
{
	*type = __atomic_load_n(&source_type, __ATOMIC_SEQ_CST);
	*reading = __atomic_load_n(&source_reading, __ATOMIC_SEQ_CST);
	return __atomic_load_n(&source_on, __ATOMIC_SEQ_CST);
}
static void
plug(uint32_t type)
{
	__atomic_store_n(&source_type, type, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&source_reading, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&source_on, type != 0, __ATOMIC_SEQ_CST);
}
bool hakios_board_has(uint32_t feature) { return feature == HAKIOS_HAS_MODEM_SM8850; }
uint64_t kvtophys(vm_offset_t va) { return va; }
vm_offset_t ml_io_map(vm_offset_t pa, vm_size_t size) { CHECK(size == 0x1000, "%#lx", (unsigned long)pa); return pa; }

/* ---- the registers ---- */
static uint32_t *
word(vm_offset_t a)
{
	for (unsigned i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
		if (a >= blocks[i].base && a < blocks[i].base + 0x1000) {
			return &blocks[i].words[(a - blocks[i].base) / 4];
		}
	}
	CHECK(false, "no register at %#lx", (unsigned long)a);
	return NULL;
}

static bool
clocked(void)
{
	return (gcc[G_GDSCR / 4] >> 31) && !(gcc[G_BCR / 4] & 1) && !(gcc[G_MASTER / 4] >> 31);
}

uint32_t
hakios_test_rd(vm_offset_t a)
{
	uint32_t *w = word(a), v;

	pthread_mutex_lock(&model);
	CHECK((a & ~0xfffull) != DWC_PA || clocked(), "the core is read without its clock: on the phone that hangs");
	v = w != NULL ? *w : 0;
	pthread_mutex_unlock(&model);
	return v;
}

static void
event(uint32_t e)                       /* (model held) */
{
	uint32_t *ring_ = (uint32_t *)((uint64_t)D(GEVNTADRHI) << 32 | D(GEVNTADRLO));
	static uint32_t at;
	static uint32_t *was;

	if (was != ring_ || events_in == 0) {
		was = ring_;
		at = 0;
	}
	if (ring_ == NULL) {
		return;
	}
	events_in++;
	ring_[at] = e;
	at = (at + 1) % (EV_BYTES / 4);
	D(GEVNTCOUNT) += 4;
}

static void
command(uint32_t p, uint32_t v)         /* (model held) */
{
	uint64_t trb = (uint64_t)D(DEPCMD(p) - 4) << 32 | D(DEPCMD(p) - 8);

	if (p >= NPHYS) {
		CHECK(false, "a command to endpoint %u", p);
		return;
	}
	switch (v & 0xf) {
	case C_START:
		CHECK(!xfer[p].on, "endpoint %u: a second transfer", p);
		xfer[p].trb = (volatile uint32_t *)trb;
		CHECK(xfer[p].trb[3] & TRB_HWO, "endpoint %u: not the core's", p);
		xfer[p].on = true;
		break;
	case C_END:
		CHECK(((v >> 16) & 0x7f) == p + 1 || !xfer[p].on, "endpoint %u: resource %u", p, v >> 16);
		xfer[p].on = false;
		break;
	case C_SETSTALL:
		stalls++;
		break;
	default:
		break;
	}
	D(DEPCMD(p)) = (p + 1) << 16;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	uint32_t *w = word(a), o = (uint32_t)(a & 0xfff);

	pthread_mutex_lock(&model);
	writes++;
	CHECK((a & ~0xfffull) != DWC_PA || clocked(), "the core is written without its clock");
	CHECK(a < SMMU_PA, "the SMMU is written");
	if (w == NULL) {
		goto out;
	}
	if (w >= gcc && w < gcc + 0x400) {
		if (o == G_GDSCR) {
			v = (v & 1) || gdsc_dead ? v & ~(1u << 31) : v | 1u << 31;
		} else if (o != G_BCR) {
			v = v & 1 ? v & ~(1u << 31) : v | 1u << 31;
		}
		*w = v;
	} else if (w >= dwc && w < dwc + 0x400) {
		uint32_t reg = 0xc000 + o;

		if (reg == GEVNTCOUNT) {
			CHECK((v & 0xfffc) <= D(GEVNTCOUNT), "more events given back than there were");
			D(GEVNTCOUNT) -= v & 0xfffc;
		} else if (reg == DCTL) {
			D(DCTL) = v & ~CSFTRST;
			D(DSTS) = v & RUN_STOP ? D(DSTS) & ~DEVCTRLHLT : D(DSTS) | DEVCTRLHLT;
		} else {
			*w = v;
			if (reg >= DEPCMD(0) && (reg & 0xf) == 0xc && (v & CMDACT)) {
				command((reg - DEPCMD(0)) / 16, v);
			}
		}
	} else {
		*w = v;
	}
out:
	pthread_mutex_unlock(&model);
}

/* the block as the loader leaves it: off, the SMMU letting stream 0x40 through */
static void
found_off(void)
{
	gcc[G_GDSCR / 4] = 1;
	for (unsigned i = 0; i < BRANCHES; i++) {
		gcc[branches[i] / 4] = 1u << 31;
	}
	D(GSNPSID) = 0x33313230;
	D(DSTS) = DEVCTRLHLT;
	D(GHWPARAMS7) = 0x04000000;
	D(GHWPARAMS0) = 0x4000;
	smmu[0x20 / 4] = 64;
	smmu[0x24 / 4] = 7u << 28;
	smmu[0x800 / 4 + 3] = 0x80000040;
	smmu[0xc00 / 4 + 3] = 1u << 16;
}

/* ---- the computer ---- */
#define UNTIL(cond, ms) ({ bool is_; unsigned n_ = (ms) * 2; \
	for (;;) { pthread_mutex_lock(&model); is_ = (cond); pthread_mutex_unlock(&model); if (is_ || n_-- == 0) { break; } usleep(500); } is_; })

static bool
is(uint32_t p, uint32_t type)
{
	return xfer[p].on && ((xfer[p].trb[3] >> 4) & 0x3f) == type;
}

/* the transfer of endpoint p done with `got` bytes of it moved (model held) */
static uint32_t
done(uint32_t p, uint8_t *to, const uint8_t *from, uint32_t got)
{
	volatile uint32_t *t = xfer[p].trb;
	uint32_t n = t[2] & 0xffffff;
	uint8_t *at = (uint8_t *)((uint64_t)t[1] << 32 | t[0]);

	got = got < n ? got : n;
	if (to != NULL) {
		memcpy(to, at, got);
	}
	if (from != NULL) {
		memcpy(at, from, got);
	}
	t[2] = n - got;
	t[3] &= ~TRB_HWO;
	xfer[p].on = false;
	event(p << 1 | 1u << 6);
	return got;
}

/* a control transfer: the bytes that came back (or went), -1 for a stall */
static int
control(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length, uint8_t *data)
{
	uint8_t s[8] = { type, request, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8), (uint8_t)length,
		(uint8_t)(length >> 8) };
	unsigned before = stalls;
	bool in = (type & 0x80) != 0;
	int got = 0;

	if (!UNTIL(is(0, T_SETUP), 1000)) {
		CHECK(false, "no SETUP is waited for");
		return -1;
	}
	pthread_mutex_lock(&model);
	done(0, NULL, s, 8);
	if (length == 0) {
		event(1u << 1 | 3u << 6 | 2u << 12);
	}
	pthread_mutex_unlock(&model);
	if (length != 0) {
		if (!UNTIL(is(in, T_DATA) || stalls != before, 1000) || stalls != before) {
			return -1;
		}
		pthread_mutex_lock(&model);
		got = (int)done(in, in ? data : NULL, in ? NULL : data, length);
		event((uint32_t)!in << 1 | 3u << 6 | 2u << 12);
		pthread_mutex_unlock(&model);
	}
	if (!UNTIL(is(length == 0 || !in, length == 0 ? T_STATUS2 : T_STATUS3) || stalls != before, 1000) || stalls != before) {
		return -1;
	}
	pthread_mutex_lock(&model);
	done(length == 0 || !in, NULL, NULL, 0);
	pthread_mutex_unlock(&model);
	return got;
}

static bool
taken(void)
{
	uint8_t d[256];

	pthread_mutex_lock(&model);
	D(DSTS) &= ~(0xfu << 18 | 7u);
	event(1u | 1u << 8);
	event(1u | 2u << 8);
	pthread_mutex_unlock(&model);
	CHECK(UNTIL(D(GEVNTCOUNT) == 0, 1000), "the reset is taken in");
	CHECK(control(0x80, 6, 0x0100, 0, 64, d) == 18 && d[1] == 1 && d[7] == 64, "device descriptor");
	CHECK(control(0, 5, 9, 0, 0, NULL) == 0 && UNTIL(((D(DCFG) >> 3) & 0x7f) == 9, 100), "address");
	CHECK(control(0x80, 6, 0x0200, 0, 255, d) == 75 && d[2] == 75 && d[66] == 2, "configuration, packets of 512");
	CHECK(control(0x80, 6, 0x0302, 0x409, 255, d) == 2 + 2 * (int)strlen(s_product) && d[2] == 'p', "name");
	CHECK(control(0x80, 6, 0x0f00, 0, 5, d) == -1, "no BOS: a stall");
	CHECK(control(0, 9, 1, 0, 0, NULL) == 0, "configured after a stall");
	return UNTIL(is(P_OUT, T_NORMAL), 1000);
}

static int
opened(void)
{
	uint8_t coding[7] = { 0x00, 0x10, 0x0e, 0, 0, 0, 8 }, back[7] = { 0 };

	CHECK(control(0x21, 0x20, 0, 0, 7, coding) == 7 && control(0xa1, 0x21, 0, 0, 7, back) == 7 && memcmp(coding, back, 7) == 0, "line coding");
	return control(0x21, 0x22, 3, 0, 0, NULL);
}

static char text[1 << 20];
static uint32_t text_len;
static bool
reads(const char *word_, unsigned ms)
{
	for (unsigned i = 0; i < ms; i++) {
		if (UNTIL(is(P_IN, T_NORMAL), 1)) {
			pthread_mutex_lock(&model);
			text_len += done(P_IN, (uint8_t *)text + text_len, NULL, IN_BYTES);
			pthread_mutex_unlock(&model);
			text[text_len] = 0;
		}
		if (strstr(text, word_) != NULL) {
			return true;
		}
	}
	return false;
}
#define SHOWN ((D(DCTL) & RUN_STOP) != 0)
#define POWER ((gcc[G_GDSCR / 4] >> 31) != 0)

/* ---- the scenarios ---- */
static void
off(void)
{
	found_off();
	hakios_usb_console_init();
	plug(CHARGER_SDP);
	usleep(600000);
	hakios_usb_quiesce();
	CHECK(writes == 0 && log_text[0] == 0, "nothing without the boot-arg");
}

static void
looks(void)
{
	found_off();
	boot_args = "usb=2";
	hakios_usb_console_init();
	plug(CHARGER_SDP);
	usleep(600000);
	hakios_usb_quiesce();
	CHECK(writes == 0 && strstr(log_text, "stream 0x40: slot 3") != NULL && strstr(log_text, "through") != NULL, "%s", log_text);
}

static void
refuses(uint32_t s2cr, uint32_t cr0, bool there)
{
	found_off();
	smmu[0] = cr0;
	smmu[0x800 / 4 + 3] = there ? 0x80000040 : 0;
	smmu[0xc00 / 4 + 3] = s2cr;
	bank[0] = 1;
	boot_args = "usb=1";
	hakios_usb_console_init();
	plug(CHARGER_SDP);
	usleep(700000);
	CHECK(writes == 0 && u.state == S_FAIL, "nothing is started: state %u", u.state);
	hakios_usb_quiesce();
	CHECK(writes == 0, "nor touched at the end");
}
static void translated(void) { refuses(0, 0, true); }
static void faulted(void) { refuses(2u << 16, 0, true); }
static void unknown(void) { refuses(0, 1u << 10, false); }

static void
start(uint32_t type)
{
	found_off();
	boot_args = "usb=1";
	put("the first words\n");
	hakios_usb_console_init();
	plug(type);
}

static void
wall(void)
{
	static const uint8_t walls[] = { CHARGER_DCP, CHARGER_HVDCP2, CHARGER_HVDCP3, CHARGER_HVDCP3P5, CHARGER_FLOAT, CHARGER_UNKNOWN };

	start(CHARGER_DCP);
	for (unsigned i = 0; i < sizeof(walls); i++) {
		plug(walls[i]);
		usleep(700000);
	}
	CHECK(writes == 0, "not shown to a wall charger");
	CHECK(!usb_may_show(CHARGER_SDP, MS(3000) - 1) && usb_may_show(CHARGER_SDP, MS(3000)) && !usb_may_show(CHARGER_PPS, MS(3000)), "times");
}

static void
computer(void)
{
	unsigned before;

	start(CHARGER_SDP);
	CHECK(UNTIL(SHOWN, 2000), "shown");
	CHECK(taken(), "configured");
	put("before it is opened\n");
	usleep(50000);
	CHECK(!xfer[P_IN].on, "nothing is sent before the port is opened");
	CHECK(opened() == 0, "opened");
	CHECK(reads("before it is opened\n", 1000) && strncmp(text, "the first words\n", 16) == 0, "from the start: %.40s", text);
	put("live\n");
	CHECK(reads("live\n", 1000), "and live");
	pthread_mutex_lock(&model);
	done(P_OUT, NULL, (const uint8_t *)"reboot\n", 7);
	pthread_mutex_unlock(&model);
	CHECK(UNTIL(is(P_OUT, T_NORMAL), 1000) && u.out_bytes == 7, "what comes in is counted, no more");
	/* closed and opened again: from the start again, nothing lost */
	CHECK(control(0x21, 0x22, 0, 0, 0, NULL) == 0 && control(0x21, 0x22, 1, 0, 0, NULL) == 0, "again");
	text_len = 0;
	CHECK(reads("live\n", 1000) && strstr(text, "the first words\n") != NULL && ring_drops == 0, "all of it again");
	/* the cable out */
	before = u.cmd_errors;
	plug(0);
	CHECK(UNTIL(!SHOWN && !POWER, 1000) && u.cmd_errors == before, "gone, and the block off again");
	for (unsigned i = 0; i < BRANCHES; i++) {
		CHECK(gcc[branches[i] / 4] >> 31, "branch %u still on", i);
	}
	CHECK((tcsr[T_USB2_CLKREF / 4] & 1) == 0 && the_tap == NULL, "the reference clock too");
	plug(CHARGER_CDP);
	CHECK(UNTIL(SHOWN, 2000) && taken(), "and back");
}

static void
nobody_there(void)
{
	start(CHARGER_PD);
	for (unsigned i = 0; i < 3; i++) {
		CHECK(UNTIL(SHOWN, 2000), "shown, %u", i);
		D(DSTS) |= 3u << 18;
		CHECK(UNTIL(!SHOWN, 2000), "nobody answers: gone, %u", i);
		usleep(700000);
		CHECK(!SHOWN, "not before the charger's side was asked again");
		plug(CHARGER_PD);
	}
	usleep(900000);
	CHECK(!SHOWN && u.shows == 3, "three times is enough: %u", u.shows);
	plug(0);
	usleep(100000);
	plug(CHARGER_SDP);
	CHECK(UNTIL(SHOWN, 2000), "another cable is another matter");
}

static void
swapped(void)
{
	start(CHARGER_SDP);
	CHECK(UNTIL(SHOWN, 2000) && taken(), "a computer");
	plug(CHARGER_HVDCP3);
	CHECK(UNTIL(!SHOWN, 1000), "a fast charger in its place: gone at once");
}

static void
ends(void)
{
	start(CHARGER_SDP);
	CHECK(UNTIL(SHOWN, 2000) && taken() && opened() == 0 && reads("the first words\n", 1000), "a computer that reads");
	source_on = false;              /* (the thread is out of the way: on the phone the other processors are off by now) */
	source_on = true;
	usleep(20000);
	put("panic: the last words\n");
	hakios_usb_quiesce();
	CHECK(!SHOWN && D(DEVTEN) == 0 && D(GEVNTADRLO) == 0, "halted");
	for (unsigned p = 0; p < NPHYS; p++) {
		CHECK(!xfer[p].on, "endpoint %u may still write to memory", p);
	}
	hakios_usb_quiesce();
}

static void
no_power(void)
{
	gdsc_dead = true;
	start(CHARGER_SDP);
	usleep(3000000);
	CHECK(!SHOWN && strstr(log_text, "three times without success") != NULL && (gcc[G_GDSCR / 4] & 1), "%s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } all[] = { { "off", off }, { "looks", looks }, { "translated", translated },
		{ "faulted", faulted }, { "unknown", unknown }, { "wall", wall }, { "computer", computer }, { "nobody", nobody_there },
		{ "swapped", swapped }, { "ends", ends }, { "no_power", no_power } };

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (argc < 2) {
			puts(all[i].name);
		} else if (strcmp(argv[1], all[i].name) == 0) {
			all[i].run();
			printf("usb_console_test %s: %s\n", argv[1], failures ? "FAILED" : "ok");
			fflush(stdout);
			_exit(failures != 0);
		}
	}
	return argc < 2 ? 0 : 2;
}
