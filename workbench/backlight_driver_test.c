/*
 * The backlight driver itself (drivers/board/backlight.c),
 * run as a host program: the kernel's interfaces are workbench/fakekernel, the registers a model of the
 * hardware's (a Qualcomm DSI controller 2.5 and the display's clocks, as Linux's SDE driver and the phones'
 * device trees describe them). workbench/run.sh builds it for the host and for aarch64, the second run
 * under qemu-aarch64 (so the driver's arm64 code runs, its barriers included).
 *
 *   backlight_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

/* ---- the hardware's model ----------------------------------------------------------------------- */

#define DSI_BASE        0x0ae94000u
#define GCC_BASE        0x00100000u
#define DISPCC_BASE     0x0af00000u

struct dsi_model {
	uint32_t version, ctrl, status, dma_ctrl, length, tpg, int_enables, int_status;
	uint32_t fifo[16];
	unsigned fifo_n;
	bool deaf;                      /* never says a command was sent */
	unsigned deaf_for;              /* ... or not for so many commands, from the next on */
	bool erring;                    /* every command ends with the error bit (INT_CTRL bit 24) set */
	unsigned reads_since_clear;     /* (video mode: a frame ends a few reads after VIDEO_DONE was cleared) */
	unsigned busy_reads;            /* (command mode: so many reads of STATUS busy after a command) */
	/* what the panel was sent */
	uint32_t sent[4096];
	unsigned sent_n;
	unsigned errors;                /* something done out of the protocol */
	char error[160];
	unsigned accesses;
	unsigned writes;                /* writes into the controller's registers */
	bool cmd_mode_during_send;
	bool to_be_emptied, reset_asked;        /* the FIFO after a command: reset before the next */
} m;

struct clock_model {
	uint32_t gcc_disp_ahb, gdsc, ahb;
	uint32_t gdsc_offset, ahb_offset;
} c;

/* the display's own registers (the colour blocks behind the mixers, and CTL 0's flush): popsicle's, for `colour' */
#define MDP_BASE        0x09801000u
static struct {
	uint32_t reg[0x1a0000 / 4], taken[2][0x90 / 4];
	unsigned writes, frames;        /* frames: how often a flush was taken */
	bool deaf;                      /* takes no flush */
} mdp;

/*
 * ... and for the frames the display reads itself (`half_*', `direct_*'): the pipes as pandora's UEFI leaves them, the display's
 * bank of the SMMU, a counter of the panel's frames; what the pipes hold when a flush is taken is what is shown
 */
#define SMMU_BASE       0x15000000u
#define SMMU_BANK       2u
#define SMMU_CB         (SMMU_BASE + (128 + SMMU_BANK) * 0x1000u)
#define VIG(n)          (0x2b000u + 0x9000u * (n))
static struct {
	bool on;                        /* pipes and SMMU are there */
	bool forgets;                   /* the FP16 block does not keep what is written */
	bool faults;                    /* a fault at a half-float frame */
	bool stops;                     /* the panel's frames stop at one */
	bool deaf_half;                 /* a flush with half floats in the pipes is not taken */
	uint32_t cb[0x1000 / 4];
	uint32_t shown[2][0x3000 / 4];  /* the pipes' registers at the last flush */
	unsigned flushes, format_writes;
	uint32_t panel_frames;
	unsigned late, tear_reads;      /* a flush waits so many looks; how often the tear check's counter was read */
} dd_model;

static bool
model_half(void)
{
	return mdp.reg[(VIG(0) + 0x1000) / 4] == 0x337ff;
}

static void
model_error(const char *what)
{
	m.errors++;
	snprintf(m.error, sizeof(m.error), "%s", what);
	fprintf(stderr, "MODEL: %s\n", what);
}

/* the command in the FIFO, read as the controller would, then what the panel does with it */
/* the interface's own sending of the picture (tear check and autorefresh): how it may be changed, and when the panel may be lit */
#define TEAR_BASE       (MDP_BASE + 0x18e280)
#define TEAR_HEIGHT     2622u
static struct {
	bool on;
	uint32_t vsync, autorefresh, line, changes, slowest;
} tear;

static uint32_t
tear_rd(uint32_t at)
{
	switch (at) {
	case 0x08: return tear.vsync;
	case 0x0c: return 0xfff0u << 16 | TEAR_HEIGHT;
	case 0x30:
		if (tear.line != 0 && (tear.line += 700) >= TEAR_HEIGHT) {
			tear.line = 0;
		}
		return tear.line;
	case 0x34: return tear.autorefresh;
	default: return 0;
	}
}

static void
tear_wr(uint32_t at, uint32_t v)
{
	if (at == 0x08) {
		if ((tear.vsync ^ v) != 1u << 20) {
			model_error("the tick's setting changed in more than the tick");
		}
		tear.vsync = v;
	} else if (at == 0x34) {
		if (tear.vsync & (1u << 20)) {
			model_error("autorefresh changed with the panel's tick connected");
		}
		if (v != 0 && (tear.autorefresh != 0 || tear.line != 0)) {
			model_error("autorefresh set over another, or in the middle of a frame");
		}
		if (v == 0) {
			tear.line = 1;          /* (a frame is just under way) */
		}
		tear.autorefresh = v;
		tear.changes++;
		tear.slowest = v != 0 && (v & 0xffff) > tear.slowest ? v & 0xffff : tear.slowest;
	} else {
		model_error("write to a tear check register the driver has no business with");
	}
}

static void
model_trigger(void)
{
	uint8_t b[64];
	unsigned type;

	if ((m.ctrl & 1) == 0) {
		model_error("triggered with the controller off");
	}
	if ((m.ctrl & 4) == 0) {
		model_error("triggered without the command engine");
	}
	if (m.tpg != ((1u << 1) | (1u << 2) | (3u << 16))) {
		model_error("triggered without the TPG DMA FIFO selected");
	}
	if ((m.dma_ctrl & (1u << 28)) == 0 || (m.dma_ctrl & (3u << 30)) != 0) {
		model_error("triggered without embedded mode, or broadcast");
	}
	if (m.dma_ctrl & (1u << 26)) {
		model_error("triggered in low power mode: a panel takes its brightness at high speed");
	}
	/* a command goes between two frames: after one's end (video), not while one is on its way (command) */
	if ((m.ctrl & 2) && !(m.int_status & 0x10000)) {
		model_error("triggered in the middle of a frame (video mode)");
	}
	if (!(m.ctrl & 2) && m.busy_reads != 0) {
		model_error("triggered while a frame is on its way to the panel (command mode)");
	}
	if (m.to_be_emptied) {
		model_error("the FIFO was not emptied after the command before");
	}
	m.to_be_emptied = true;
	if (m.fifo_n == 0 || (m.fifo_n & 1) != 0 || m.length == 0 || m.length > m.fifo_n * 4 || (m.length & 3) != 0) {
		model_error("FIFO words and length do not agree");
	}
	m.cmd_mode_during_send = (m.ctrl & 4) != 0;
	for (unsigned i = 0; i < m.fifo_n && i < 16; i++) {
		memcpy(b + 4 * i, &m.fifo[i], 4);
	}
	type = b[2] & 0x3f;
	if ((b[3] & 0x80) == 0) {
		model_error("not marked the last command");
	}
	if (type == 0x39) {
		unsigned wc = b[0] | b[1] << 8;

		if (wc != 3 || (b[3] & 0x40) == 0 || b[4] != 0x51) {
			model_error("long write that is not 0x51 with two bytes");
		}
		m.sent[m.sent_n++ % 4096] = (uint32_t)b[5] << 8 | b[6];     /* the panels here: MSB first (0: dark) */
	} else if (type == 0x15) {
		if (b[0] != 0x51) {
			model_error("short write that is not 0x51");
		}
		m.sent[m.sent_n++ % 4096] = b[1];
	} else {
		model_error("neither a DCS short nor a long write");
	}
	if (tear.on && type == 0x39 && (b[5] | b[6]) != 0 && (tear.autorefresh & 0xffff) != 1) {
		model_error("lit while the picture is sent once a second");
	}
	m.fifo_n = 0;
	if (m.deaf_for != 0) {
		m.deaf_for--;
	} else if (!m.deaf) {
		m.int_status |= 1;              /* CMD_MODE_DMA_DONE */
	}
	if (m.erring) {
		m.int_status |= 0x1000000;      /* DSI_ERROR */
	}
	m.busy_reads = 3;
}

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (a >= DSI_BASE && a < DSI_BASE + 0x400) {
		m.accesses++;
		switch (a - DSI_BASE) {
		case 0x000: return m.version;
		case 0x004: return m.ctrl;
		case 0x008:
			if (m.busy_reads) {
				m.busy_reads--;
				return m.status | 4;
			}
			return m.status;
		case 0x03c: return m.dma_ctrl;
		case 0x110:
			if ((m.ctrl & 2) && !(m.int_status & 0x10000) && ++m.reads_since_clear > 3) {
				m.int_status |= 0x10000;        /* the frame ends */
			}
			return m.int_status | m.int_enables;
		default: return 0;
		}
	}
	if (a == GCC_BASE + 0x27004) {
		return c.gcc_disp_ahb;
	}
	if (tear.on && a >= TEAR_BASE && a < TEAR_BASE + 0x40) {
		return tear_rd((uint32_t)(a - TEAR_BASE));
	}
	if (dd_model.on && a == MDP_BASE + 0x18e0ac) {
		dd_model.panel_frames += !(dd_model.stops && model_half());
		return dd_model.panel_frames;
	}
	if (dd_model.on && a == SMMU_CB + 0x58 && dd_model.faults && model_half()) {
		return 0x402;
	}
	if (dd_model.on && a >= SMMU_CB && a < SMMU_CB + 0x1000) {
		return dd_model.cb[(a - SMMU_CB) / 4];
	}
	if (dd_model.on && a >= SMMU_BASE && a < SMMU_BASE + 0x2000) {
		switch (a - SMMU_BASE) {
		case 0x20: return 4;                                    /* groups, banks */
		case 0x24: return 8;
		case 0x800 + 4: return 0x80020800u;                     /* group 1: the display's streams */
		case 0xc00 + 4: return SMMU_BANK;
		case 0x1000 + 4 * SMMU_BANK: return 0x1f000;
		default: return 0;
		}
	}
	if (a >= MDP_BASE && a < MDP_BASE + sizeof(mdp.reg)) {
		dd_model.tear_reads += a == MDP_BASE + 0x18e298;
		if (dd_model.late != 0 && a == MDP_BASE + 0x1f018 && mdp.reg[0x1f018 / 4] != 0 && --dd_model.late == 0) {
			mdp.reg[0x1f018 / 4] = 0;
		}
		return mdp.reg[(a - MDP_BASE) / 4];
	}
	if (a == DISPCC_BASE + c.gdsc_offset) {
		return c.gdsc;
	}
	if (a == DISPCC_BASE + c.ahb_offset) {
		return c.ahb;
	}
	model_error("read of a register the driver has no business with");
	return 0;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	const uint32_t status_bits = 0x1u | 0x100u | 0x400u | 0x1000u | 0x4000u | 0x10000u | 0x100000u | 0x1000000u |
	    0x10000000u | 0x40000000u;

	if (a >= DSI_BASE && a < DSI_BASE + 0x400) {
		m.accesses++;
		m.writes++;
		switch (a - DSI_BASE) {
		case 0x004:
			m.ctrl = v;
			return;
		case 0x03c:
			m.dma_ctrl = v;
			return;
		case 0x04c:
			m.length = v;
			return;
		case 0x090:
			if (v == 1) {
				model_trigger();
			}
			return;
		case 0x110:
			m.int_status &= ~(v & status_bits);     /* written 1: cleared */
			m.int_enables = v & ~status_bits;
			if (v & 0x10000) {
				m.reads_since_clear = 0;
			}
			return;
		case 0x15c:
			m.tpg = v;
			return;
		case 0x17c:
			if (m.tpg == 0) {
				model_error("FIFO written with the TPG off");
			}
			if (m.fifo_n < 16) {
				m.fifo[m.fifo_n++] = v;
			}
			return;
		case 0x1ec:
			if (v == 0) {
				m.fifo_n = 0;
				m.to_be_emptied = m.to_be_emptied && !m.reset_asked;
			}
			m.reset_asked = v == 1;
			return;
		default:
			model_error("write to a DSI register the driver has no business with");
			return;
		}
	}
	if (a == GCC_BASE + 0x27004) {
		c.gcc_disp_ahb = v;
		return;
	}
	if (tear.on && a >= TEAR_BASE && a < TEAR_BASE + 0x40) {
		tear_wr((uint32_t)(a - TEAR_BASE), v);
		return;
	}
	if (a >= MDP_BASE && a < MDP_BASE + sizeof(mdp.reg)) {
		uint32_t at = (uint32_t)(a - MDP_BASE), in = (at - 0x105000) % 0x8000;

		if (dd_model.on && at >= VIG(0) && at < VIG(2)) {
			uint32_t of = (at - VIG(0)) % 0x9000;

			dd_model.format_writes += of == 0x1000 || of == 0x1004 || (of >= 0x1150 && of < 0x117c);
			if (!(dd_model.forgets && of >= 0x1150 && of < 0x117c)) {
				mdp.reg[at / 4] = v;
			}
			return;
		}
		if (dd_model.on && at == 0x1f018) {
			if (dd_model.deaf_half && model_half()) {
				mdp.reg[at / 4] = v;
				return;
			}
			/* (taken at once: the model's display is between two frames) */
			dd_model.flushes++;
			for (unsigned p = 0; p < 2; p++) {
				memcpy(dd_model.shown[p], &mdp.reg[VIG(p) / 4], sizeof(dd_model.shown[p]));
			}
			mdp.reg[at / 4] = dd_model.late != 0 ? v : 0;
			return;
		}
		if (dd_model.on && at == 0x1f01c) {
			return;
		}
		mdp.writes++;
		if (!(at >= 0x105000 && at < 0x115000 && (in == 0x1700 || (in >= 0x1710 && in < 0x1734))) && at != 0x1f018 &&
		    at != 0x1f13c && at != 0x1f140) {
			model_error("write to a display register that is not the colour's");
		}
		mdp.reg[at / 4] = v;
		return;
	}
	if (dd_model.on && a >= SMMU_CB && a < SMMU_CB + 0x1000) {
		if (a != SMMU_CB + 0x58) {
			dd_model.cb[(a - SMMU_CB) / 4] = v;
		}
		return;
	}
	if (a == DISPCC_BASE + c.ahb_offset) {
		c.ahb = v & 1 ? v & ~0x80000000u : v | 0x80000000u;     /* on when asked */
		return;
	}
	model_error("write to a register the driver has no business with");
}

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	return phys;            /* (an address of the model's: hakios_test_rd/wr tell them apart) */
}

vm_offset_t
ml_io_map_wcomb(vm_offset_t phys, vm_size_t size)
{
	return ml_io_map(phys, size);
}

/* (every page has an address of its own, the kernel's: none where the frames the display reads itself are not modelled) */
uint64_t
kvtophys(vm_offset_t va)
{
	return dd_model.on ? (uint64_t)va & 0xffffffffffffull : 0;
}

/* ---- the driver, and the board table it reads (arch/arm64/boot/dts/, through tools/boards.py) -------------- */

#include "board/board.c"
#define HAKIOS_MMIO_TEST 1
#ifndef __aarch64__     /* the host has no "dsb" nor "dc cvac": __asm__ volatile (...) is nothing in the driver here */
#define __asm__         (void)0
#define volatile(...)
#endif
void hakios_idle_probe_poke(void);
void hakios_idle_probe_poke(void) {}
#include "board/backlight.c"
#ifndef __aarch64__
#undef __asm__
#undef volatile
#endif
#include "board/comp_core.h"

/* ---- the scenarios ------------------------------------------------------------------------------ */

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* wait (up to `ms`) until `cond` holds */
#define WAIT_FOR(cond, ms) do { for (int waited_ = 0; !(cond) && waited_ < (ms); waited_ += 5) usleep(5000); } while (0)

/*
 * Wait until the driver has stopped talking to the controller (no access for a tenth of a second): a
 * command is noted by the model the moment it is triggered, and the driver still has the FIFO to empty
 * and the controller's setup to put back after that.
 */
static void
settle(void)
{
	for (int tries = 0; tries < 40; tries++) {
		unsigned before = m.accesses;

		usleep(100000);
		if (m.accesses == before) {
			return;
		}
	}
}

static uint32_t
last_sent(void)
{
	return m.sent_n ? m.sent[(m.sent_n - 1) % 4096] : 0;
}

static void
phone(const char *name, bool video)
{
	board = name;
	m.version = 0x20050000;
	m.ctrl = video ? 0x1f3 : 0x1f5;         /* on, lanes, video or command */
	c.gcc_disp_ahb = 0x8000000b & ~1u;      /* (as the firmware leaves it: asked off) */
	c.gdsc = 0x80000000;
	c.ahb = 0x80000000;                     /* off */
	c.gdsc_offset = strcmp(name, "phone-cmd") == 0 ? 0x3000 : 0x1004;
	c.ahb_offset = strcmp(name, "phone-cmd") == 0 ? 0x2080 : 0x1050;
}

static void
command_panel(void)
{
	uint32_t ctrl0;

	phone("phone-cmd", false);
	ctrl0 = m.ctrl;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	CHECK(strcmp(get_string("backend"), "dcs") == 0, "%s", get_string("backend"));
	CHECK(logged("version 2.5"), "the controller's version logged");
	CHECK(logged(": 1 to 2047, 2 bytes MSB first, command mode"), "the profile said: %s", log_text);
	CHECK(c.gcc_disp_ahb & 1, "the clock controller's bus clock asked for");
	CHECK(!(c.ahb & 0x80000000u), "the display registers' clock running");
	WAIT_FOR(m.sent_n >= 1, 1000);
	CHECK(m.sent_n >= 1 && last_sent() == bl_level_to_raw(500, 1, 2047), "boot level sent: %u", last_sent());
	set("level", 1000);
	WAIT_FOR(last_sent() == 2047, 2000);
	CHECK(last_sent() == 2047, "full: %u", last_sent());
	WAIT_FOR(get("raw") == 2047, 1000);     /* (the driver notes it once the controller says it was sent) */
	CHECK(get("shown") == 1000, "shown %u", get("shown"));
	CHECK(get("raw") == 2047, "raw %u", get("raw"));
	set("level", 0);
	WAIT_FOR(last_sent() == 1, 2000);
	CHECK(last_sent() == 1, "lowest: %u", last_sent());
	settle();
	/* the ramp went down in steps, not in one jump, and never out of the panel's range */
	CHECK(m.sent_n >= 4, "%u commands", m.sent_n);
	for (unsigned i = 0; i < m.sent_n; i++) {
		CHECK(m.sent[i] >= 1 && m.sent[i] <= 2047, "command %u: %u", i, m.sent[i]);
	}
	CHECK(m.ctrl == ctrl0, "the controller's setup as it was: %#x", m.ctrl);
	CHECK(m.tpg == 0 && m.fifo_n == 0, "the TPG off and the FIFO empty after");
	CHECK(m.errors == 0, "%s", m.error);
	hakios_backlight_quiesce();
	CHECK(last_sent() == 0x133, "left at the init level for the loader: %u", last_sent());
}

/* what the firmware left in the controller's setup for commands is put aside for a command and put back */
static void
setup_put_back(void)
{
	const uint32_t left = (3u << 30) | (1u << 26) | 0x55;   /* broadcast to both controllers, low power, and more */

	phone("phone-cmd", false);
	m.dma_ctrl = left;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	WAIT_FOR(m.sent_n >= 1, 1000);
	set("level", 900);
	WAIT_FOR(last_sent() == bl_level_to_raw(900, 1, 2047), 3000);
	settle();
	CHECK(last_sent() == bl_level_to_raw(900, 1, 2047) && m.sent_n >= 2, "commands were sent: %u, the last %u", m.sent_n, last_sent());
	CHECK(m.errors == 0, "each to this controller alone, at high speed: %s", m.error);
	CHECK(m.dma_ctrl == left, "and the setup is as the firmware left it: %#x", m.dma_ctrl);
	/* a send cut off half way (the other cores stopped as it ran) leaves its own setup and words in the FIFO: the run's
	 * end's send does not take that setup for the firmware's, and starts from an empty FIFO */
	m.dma_ctrl = (left & ~((3u << 30) | (1u << 26))) | (1u << 28);
	m.tpg = 1;
	hakios_backlight_quiesce();
	CHECK(m.dma_ctrl == left, "at the run's end, the firmware's setup put back, not a cut-off send's: %#x", m.dma_ctrl);
	CHECK(m.errors == 0, "%s", m.error);
}

/* a controller without the command FIFO (before 2.2), and one the firmware did not leave running: not touched */
/* the first version that has the command FIFO, 2.2, is used; 2.1 is not */
static void
controller_2_2(void)
{
	phone("phone-cmd", false);
	m.version = 0x20020000;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	WAIT_FOR(m.sent_n >= 1, 1000);
	CHECK(m.sent_n >= 1 && !logged("not a DSI controller of 2.2"), "2.2: the level sent: %s", log_text);
}

static void
controller_2_1(void)
{
	phone("phone-cmd", false);
	m.version = 0x20010000;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	usleep(200000);
	CHECK(logged("not a DSI controller of 2.2 or later") && m.sent_n == 0, "2.1: not touched: %s", log_text);
}

static void
controller_not_usable(void)
{
	phone("phone-cmd", false);
	m.version = 0x10030000;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	usleep(300000);
	CHECK(logged("not a DSI controller of 2.2 or later"), "an old controller is said to be one: %s", log_text);
	CHECK(m.sent_n == 0 && m.writes == 0 && m.errors == 0, "and nothing is written into it: %u commands, %u writes", m.sent_n, m.writes);
	set("level", 1000);
	usleep(300000);
	CHECK(m.sent_n == 0 && m.writes == 0, "nor later, when a level is asked for");
}

static void
controller_off(void)
{
	phone("phone-cmd", false);
	m.ctrl &= ~1u;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	usleep(300000);
	CHECK(logged("the controller is off (the firmware did not leave the panel lit through it)"), "said: %s", log_text);
	CHECK(m.sent_n == 0 && m.writes == 0 && m.errors == 0, "nothing is written into it: %u commands, %u writes", m.sent_n, m.writes);
}

/* a board file that says command mode on a phone whose controller runs a video panel: the controller is believed */
static void
panel_of_the_other_mode(void)
{
	uint32_t ctrl0;

	phone("phone-cmd", true);
	ctrl0 = m.ctrl;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	CHECK(logged("the controller runs a video-mode panel, the profile says command mode: going by the controller"), "said: %s", log_text);
	WAIT_FOR(m.sent_n >= 1, 1000);
	set("level", 1000);
	WAIT_FOR(last_sent() == 2047, 3000);
	settle();
	CHECK(last_sent() == 2047, "the level is sent: %u", last_sent());
	CHECK(m.errors == 0, "as to a video panel, between two frames: %s", m.error);
	CHECK(m.cmd_mode_during_send && m.ctrl == ctrl0, "with the command engine on for the command only: %#x", m.ctrl);
}

static void
video_panel(void)
{
	phone("phone-video", true);
	boot_args = "backlight=2 bl_level=1000";
	hakios_backlight_init();
	WAIT_FOR(last_sent() == 2047, 2000);
	settle();
	CHECK(last_sent() == 2047, "the top without the high-brightness range: %u", last_sent());
	CHECK(m.cmd_mode_during_send, "the command engine on for the command");
	CHECK(!(m.ctrl & 4), "... and off again: %#x", m.ctrl);
	CHECK(m.errors == 0, "%s", m.error);
}

static void
look_only(void)
{
	phone("phone-cmd", false);
	c.gcc_disp_ahb |= 1;                    /* (the firmware's splash on the panel: the display's clocks running) */
	c.ahb &= ~0x80000000u;
	boot_args = "backlight=1";
	hakios_backlight_init();
	usleep(200000);
	CHECK(strcmp(get_string("backend"), "none") == 0, "%s", get_string("backend"));
	CHECK(logged("looking only") && logged("version 2.5"), "said what it found");
	CHECK(m.sent_n == 0 && m.fifo_n == 0 && m.tpg == 0, "nothing sent");
	CHECK(m.errors == 0, "%s", m.error);
}

/* backlight=1 with the display's clocks off (the panel dark): no clock turned on, no register behind them read, and said */
static void
look_only_clocks_off(void)
{
	uint32_t gcc_found, ahb_found;

	phone("phone-cmd", false);
	gcc_found = c.gcc_disp_ahb, ahb_found = c.ahb;
	boot_args = "backlight=1";
	hakios_backlight_init();
	usleep(200000);
	CHECK(c.gcc_disp_ahb == gcc_found, "GCC's display bus clock as found: %#x, not %#x", c.gcc_disp_ahb, gcc_found);
	CHECK(m.accesses == 0, "nothing of the DSI controller read: %u accesses", m.accesses);
	CHECK(logged("backlight=1 turns none on"), "said: %s", log_text);
	c.gcc_disp_ahb |= 1;                    /* the bus clock on, the display registers' off: that one stays off too */
	gcc_found = c.gcc_disp_ahb;
	log_text[0] = 0;
	hakios_backlight_init();
	usleep(200000);
	CHECK(c.gcc_disp_ahb == gcc_found && c.ahb == ahb_found, "the display registers' clock as found: %#x", c.ahb);
	CHECK(m.accesses == 0, "and nothing behind it read: %u accesses", m.accesses);
}

static void
off_by_default(void)
{
	phone("phone-cmd", false);
	boot_args = "";
	hakios_backlight_init();
	usleep(100000);
	CHECK(strcmp(get_string("backend"), "none") == 0, "%s", get_string("backend"));
	CHECK(m.accesses == 0, "%u accesses to the DSI controller", m.accesses);
	CHECK(!hakios_backlight_soft(), "no software light either");
}

static void
display_unpowered(void)
{
	phone("phone-cmd", false);
	c.gdsc = 0;
	boot_args = "backlight=2";
	hakios_backlight_init();
	usleep(100000);
	CHECK(m.accesses == 0, "%u accesses to an unpowered block", m.accesses);
	CHECK(strcmp(get_string("backend"), "none") == 0, "%s", get_string("backend"));
	CHECK(!(c.gcc_disp_ahb & 1), "GCC's display bus clock, turned on to look, put back off: %#x", c.gcc_disp_ahb);
}

static void
deaf_controller(void)
{
	phone("phone-cmd", false);
	m.deaf = true;
	boot_args = "backlight=2";
	hakios_backlight_init();
	WAIT_FOR(logged("no more commands this run"), 2000);
	CHECK(logged("NOT SENT"), "a command the controller did not send is said");
	set("level", 100);
	settle();
	CHECK(m.sent_n == 3, "tried three times, and nothing more is sent: %u", m.sent_n);
	CHECK(m.tpg == 0, "the TPG off even so");
}

/* one command the controller did not say it sent: tried again, and the backend goes on */
static void
one_command_lost(void)
{
	phone("phone-cmd", false);
	m.deaf_for = 1;
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	EVENTUALLY(get("raw") == bl_level_to_raw(500, 1, 2047), 2000, "the boot level, at the second try: raw %u, %u sent",
	    get("raw"), m.sent_n);
	CHECK(logged("NOT SENT") && !logged("no more commands"), "the lost one said, and no more: %s", log_text);
	set("level", 900);
	EVENTUALLY(get("raw") == bl_level_to_raw(900, 1, 2047), 2000, "and a new level is sent: raw %u", get("raw"));
	settle();
	CHECK(m.errors == 0, "%s", m.error);
}

/*
 * The display switched on in a moment its registers cannot be reached (the display block powered down):
 * nothing could be sent then, and the panel is lit once it can be, without the slider moving.
 */
static void
lit_again_after_a_failed_send(void)
{
	uint32_t lit = bl_level_to_raw(500, 1, 2047);

	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	WAIT_FOR(last_sent() == lit, 1000);
	set("power", 0);
	EVENTUALLY(last_sent() == 0 && get("raw") == 0, 1000, "dark: %u", last_sent());
	settle();
	c.gdsc = 0;
	set("power", 1);
	usleep(200000);
	CHECK(last_sent() == 0, "nothing could be sent meanwhile: %u", last_sent());
	c.gdsc = 0x80000000;
	EVENTUALLY(last_sent() == lit && get("raw") == lit, 2000, "lit again once it can be: %u, raw %u", last_sent(), get("raw"));
	settle();
	CHECK(m.errors == 0, "%s", m.error);
}

/* the same switching off: the panel taken for dark only once it was told so, and told once it can be */
static void
dark_once_told(void)
{
	uint32_t lit = bl_level_to_raw(500, 1, 2047);

	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	EVENTUALLY(last_sent() == lit && get("raw") == lit, 1000, "lit: %u", last_sent());
	settle();
	c.gdsc = 0;
	set("power", 0);
	usleep(200000);
	CHECK(last_sent() == lit && get("raw") == lit, "nothing could be sent meanwhile: %u, raw %u", last_sent(), get("raw"));
	c.gdsc = 0x80000000;
	EVENTUALLY(last_sent() == 0 && get("raw") == 0, 2000, "dark once it can be: %u, raw %u", last_sent(), get("raw"));
	settle();
	CHECK(m.errors == 0, "%s", m.error);
}

/* a controller that stopped answering (the backend stopped for the run) is tried once more at the run's end */
static void
quiesce_after_broken(void)
{
	phone("phone-cmd", false);
	m.deaf = true;
	boot_args = "backlight=2";
	hakios_backlight_init();
	WAIT_FOR(logged("no more commands this run"), 2000);
	settle();
	CHECK(last_sent() != 0x133, "(not at the loader's level already: %u)", last_sent());
	m.deaf = false;                         /* (it answers again) */
	hakios_backlight_quiesce();
	CHECK(last_sent() == 0x133 && logged("the panel back at 307"), "the loader gets a lit panel: %u", last_sent());
	CHECK(m.tpg == 0 && m.errors == 0, "%s", m.error);
}

static unsigned
times_logged(const char *text)
{
	unsigned n = 0;

	for (const char *at = strstr(log_text, text); at != NULL; at = strstr(at + 1, text)) {
		n++;
	}
	return n;
}

/*
 * The controller's error bit: one the firmware left set is not this driver's commands' error, and one
 * every command ends with is said once, not for every command (and again after a command without it).
 */
static void
controller_error(void)
{
	phone("phone-cmd", false);
	m.int_status = 0x1000000;               /* (latched before the kernel ran) */
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	EVENTUALLY(get("raw") == bl_level_to_raw(500, 1, 2047), 1000, "lit: %u", get("raw"));
	set("level", 900);
	EVENTUALLY(get("raw") == bl_level_to_raw(900, 1, 2047), 2000, "sent: %u", get("raw"));
	settle();
	CHECK(!logged("reports an error"), "the firmware's error not taken for a command's: %s", log_text);
	m.erring = true;
	set("level", 300);
	EVENTUALLY(get("raw") == bl_level_to_raw(300, 1, 2047), 2000, "sent: %u", get("raw"));
	settle();
	CHECK(times_logged("reports an error") == 1, "said once for %u commands: %s", m.sent_n, log_text);
	m.erring = false;
	set("level", 600);
	EVENTUALLY(get("raw") == bl_level_to_raw(600, 1, 2047), 2000, "sent: %u", get("raw"));
	settle();
	m.erring = true;
	set("level", 700);
	EVENTUALLY(get("raw") == bl_level_to_raw(700, 1, 2047), 2000, "sent: %u", get("raw"));
	settle();
	CHECK(times_logged("reports an error") == 2, "said again after commands without it: %s", log_text);
	CHECK(m.errors == 0, "%s", m.error);
}

/* bl_backend=soft: the light made in software, whatever the board's panel takes */
static void
backend_from_boot_arg(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_backend=soft";
	hakios_backlight_init();
	usleep(100000);
	CHECK(strcmp(get_string("backend"), "soft") == 0 && hakios_backlight_soft(), "%s", get_string("backend"));
	CHECK(m.accesses == 0, "and the DSI controller is left alone: %u accesses", m.accesses);
}

/* a DCS profile that cannot be right -- three bytes a level, or no range -- is refused, and nothing sent */
static void
incomplete_profile(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_bytes=3";
	hakios_backlight_init();
	usleep(100000);
	CHECK(logged("no complete DCS profile") && strcmp(get_string("backend"), "none") == 0, "refused: %s", log_text);
	CHECK(m.sent_n == 0, "nothing sent: %u", m.sent_n);
}

/* a DSI controller said to be at 0 (bl_dsi=0) is none: refused, and nothing touched */
static void
no_controller(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_dsi=0";
	hakios_backlight_init();
	usleep(100000);
	CHECK(logged("no complete DCS profile") && strcmp(get_string("backend"), "none") == 0, "refused: %s", log_text);
	CHECK(m.sent_n == 0 && m.accesses == 0, "nothing sent or touched: %u, %u", m.sent_n, m.accesses);
}

static void
no_range(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_min=100 bl_max=100";
	hakios_backlight_init();
	usleep(100000);
	CHECK(logged("no complete DCS profile") && strcmp(get_string("backend"), "none") == 0, "refused: %s", log_text);
}

/* a lowest number of 0 (the slider's lowest a black panel) is refused */
static void
lowest_is_dark(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_min=0";
	hakios_backlight_init();
	usleep(100000);
	CHECK(logged("no complete DCS profile") && strcmp(get_string("backend"), "none") == 0, "refused: %s", log_text);
	CHECK(m.sent_n == 0, "nothing sent: %u", m.sent_n);
}

/* one byte a level on a panel whose highest number does not fit in one: refused */
static void
one_byte_too_few(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_bytes=1";
	hakios_backlight_init();
	usleep(100000);
	CHECK(logged("no complete DCS profile") && strcmp(get_string("backend"), "none") == 0, "refused: %s", log_text);
	CHECK(m.sent_n == 0, "nothing sent: %u", m.sent_n);
}

/* bl_le=1: the two bytes of a level least significant first */
static void
least_significant_first(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_le=1 bl_level=1000";
	hakios_backlight_init();
	WAIT_FOR(m.sent_n >= 1, 1000);
	CHECK(m.sent_n >= 1 && last_sent() == ((2047 & 0xff) << 8 | 2047 >> 8), "2047 sent as ff 07: %#x", last_sent());
}

static int redraws;
static void redraw(void) { __atomic_fetch_add(&redraws, 1, __ATOMIC_RELAXED); }

static void
soft_unknown_board(void)
{
	board = "some-new-phone";
	boot_args = "backlight=2 bl_level=1000";
	CHECK(hakios_backlight_soft(), "a board not in the table: the light in software");
	hakios_backlight_set_redraw(redraw);
	hakios_backlight_init();
	usleep(100000);
	CHECK(hakios_backlight_dim() == 256, "full: %u", hakios_backlight_dim());
	set("level", 0);
	WAIT_FOR(hakios_backlight_dim() == 24, 2000);
	CHECK(hakios_backlight_dim() == 24, "the floor: %u", hakios_backlight_dim());
	CHECK(redraws > 0, "the display driver asked to show it again");
	CHECK(m.accesses == 0, "no hardware");
}

/*
 * A level that is asked for in the moment between the thread's last look and its sleep: the wake-up finds
 * nobody asleep. The thread must not then sleep on what it read before.
 */
static void
ask_for_300(void)
{
	set("level", 300);
}

static void
display_on(void)
{
	set("power", 1);
}

static void
asked_just_before_it_sleeps(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	WAIT_FOR(m.sent_n >= 1 && get("shown") == 500, 1000);
	settle();
	fake_before_wait = ask_for_300;         /* the next time the thread has nothing to do and goes to sleep for good */
	set("level", 600);
	EVENTUALLY(fake_before_wait == NULL, 5000, "the thread came to sleep once 600 was shown");
	EVENTUALLY(get("shown") == 300 && last_sent() == bl_level_to_raw(300, 1, 2047), 5000, "and what was asked for in that moment is shown: %u",
	    get("shown"));
	/* the same moment with the display switched off: switched on again just before the thread sleeps, it is lit */
	settle();
	fake_before_wait = display_on;
	set("power", 0);
	EVENTUALLY(fake_before_wait == NULL, 5000, "the thread went dark and came to sleep");
	EVENTUALLY(last_sent() == bl_level_to_raw(300, 1, 2047) && get("shown") == 300, 5000, "and the display that was switched on in that moment is lit: %u",
	    last_sent());
	settle();
	CHECK(m.errors == 0, "%s", m.error);
}

static void
automatic_brightness(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	WAIT_FOR(m.sent_n >= 1, 1000);
	set("lux", 0);
	set("auto", 1);
	WAIT_FOR(get("shown") == 60, 8000);
	CHECK(get("shown") == 60, "dark room: %u", get("shown"));
	set("lux", 30000000);                   /* sunlight */
	usleep(150000);
	CHECK(get("shown") > 60 && get("shown") < 1000, "brightening, not jumping: %u", get("shown"));
	WAIT_FOR(get("shown") == 1000, 4000);
	CHECK(get("shown") == 1000, "sun: %u", get("shown"));
	set("lux", 27000000);                   /* a cloud: within the hysteresis */
	usleep(300000);
	CHECK(get("shown") == 1000, "a flicker is not followed: %u", get("shown"));
	set("lux", 300000);                     /* an office */
	WAIT_FOR(get("shown") == 530, 10000);
	CHECK(get("shown") == 530, "office: %u", get("shown"));
	set("level", 730);                      /* the user wants it brighter */
	WAIT_FOR(get("shown") == 730, 4000);
	CHECK(get("offset") == 200, "offset %d", (int)get("offset"));
	CHECK(get("shown") == 730, "office, brighter: %u", get("shown"));
	set("lux", 0);
	WAIT_FOR(get("shown") == 260, 15000);
	CHECK(get("shown") == 260, "dark, the user's preference kept: %u", get("shown"));
	set("auto", 0);
	usleep(300000);
	CHECK(get("shown") == 260 && get("level") == 260 && get("offset") == 0, "by hand again, from where it was: %u, level %u",
	    get("shown"), get("level"));
	CHECK(m.errors == 0, "%s", m.error);
}

/* bl_smooth=1: the light moves in many small sends, by hand and by itself, and arrives where it did */
static void
smooth_brightness(void)
{
	uint32_t before;

	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=500 bl_smooth=1";
	hakios_backlight_init();
	WAIT_FOR(last_sent() == bl_level_to_raw_fine(500 * 1024, 1, 2047), 1000);
	set("lux", 0);
	set("auto", 1);
	WAIT_FOR(get("shown") == 60, 12000);
	CHECK(get("shown") == 60, "dark room: %u", get("shown"));
	before = m.sent_n;
	set("lux", 30000000);                   /* sunlight */
	usleep(150000);
	CHECK(get("shown") > 60 && get("shown") < 300, "brightening, not jumping: %u", get("shown"));
	WAIT_FOR(last_sent() == 2047, 12000);
	CHECK(last_sent() == 2047 && m.sent_n - before >= 50, "sun: %u, in %u sends", last_sent(), m.sent_n - before);
	set("auto", 0);
	set("level", 400);
	WAIT_FOR(last_sent() == bl_level_to_raw_fine(400 * 1024, 1, 2047), 4000);
	CHECK(get("shown") == 400 && last_sent() == bl_level_to_raw_fine(400 * 1024, 1, 2047), "by hand: %u", last_sent());
	set("power", 0);
	WAIT_FOR(last_sent() == 0, 1000);
	set("power", 1);
	WAIT_FOR(last_sent() == bl_level_to_raw_fine(400 * 1024, 1, 2047), 1000);
	CHECK(last_sent() == bl_level_to_raw_fine(400 * 1024, 1, 2047), "off, and on again where it was: %u", last_sent());
	CHECK(m.errors == 0, "%s", m.error);
}

static void
display_power(void)
{
	uint32_t lit;

	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=600";
	hakios_backlight_init();
	lit = bl_level_to_raw(600, 1, 2047);
	WAIT_FOR(last_sent() == lit, 1000);
	set("power", 0);                        /* the side button */
	WAIT_FOR(last_sent() == 0, 1000);
	CHECK(last_sent() == 0 && get("shown") == 0, "dark: %u", last_sent());
	set("level", 900);                      /* (moved while dark: kept for later, nothing sent) */
	usleep(200000);
	CHECK(last_sent() == 0, "still dark: %u", last_sent());
	set("power", 1);
	WAIT_FOR(last_sent() == bl_level_to_raw(900, 1, 2047), 2000);
	CHECK(last_sent() == bl_level_to_raw(900, 1, 2047), "lit again at the new level: %u", last_sent());
	set("power", 2);                        /* the idle timer's dimming */
	WAIT_FOR(last_sent() == bl_level_to_raw(150, 1, 2047), 2000);    /* (shown moves first, the command follows) */
	CHECK(get("shown") == 150 && last_sent() == bl_level_to_raw(150, 1, 2047), "dimmed: %u", last_sent());
	set("power", 1);
	WAIT_FOR(get("shown") == 900, 2000);
	CHECK(get("shown") == 900, "back: %u", get("shown"));
	set("power", 0);
	WAIT_FOR(last_sent() == 0, 1000);
	hakios_backlight_quiesce();
	CHECK(last_sent() == 0x133, "the loader gets a lit panel even after dark: %u", last_sent());
	CHECK(m.errors == 0, "%s", m.error);
}

static void
soft_power(void)
{
	board = "qemu-virt";
	boot_args = "backlight=2 bl_level=1000";
	hakios_backlight_set_redraw(redraw);
	hakios_backlight_init();
	usleep(100000);
	set("power", 0);
	WAIT_FOR(hakios_backlight_dim() == 0, 1000);
	CHECK(hakios_backlight_dim() == 0, "black: %u", hakios_backlight_dim());
	set("power", 1);
	WAIT_FOR(hakios_backlight_dim() == 256, 1000);
	CHECK(hakios_backlight_dim() == 256, "lit: %u", hakios_backlight_dim());
	CHECK(m.accesses == 0, "no hardware");
}

/* the thermal limiter's cap: the panel no brighter than it while the phone is hot, back when it is lifted */
static void
held_by_the_thermal_cap(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=1000";
	hakios_backlight_init();
	WAIT_FOR(get("shown") == 1000, 2000);
	hakios_backlight_set_cap(600);
	/* (shown moves first, the command follows: both waited for) */
	WAIT_FOR(get("shown") == 600 && last_sent() == bl_level_to_raw(600, 1, 2047), 3000);
	CHECK(get("cap") == 600 && get("shown") == 600, "held at the cap: cap %u, shown %u", get("cap"), get("shown"));
	CHECK(last_sent() == bl_level_to_raw(600, 1, 2047), "and sent: %u", last_sent());
	hakios_backlight_set_cap(5000);         /* (more than the most: the most) */
	WAIT_FOR(get("shown") == 1000 && last_sent() == 2047, 3000);
	CHECK(get("cap") == 1000 && get("shown") == 1000, "lifted: cap %u, shown %u", get("cap"), get("shown"));
	CHECK(m.errors == 0, "%s", m.error);
}

/* bl_auto=1: automatic brightness from the start, and said */
static void
automatic_from_boot_arg(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=500 bl_auto=1";
	hakios_backlight_init();
	CHECK(get("auto") == 1 && logged(", automatic"), "auto %u: %s", get("auto"), log_text);
}

/* the soft backend on a board whose DCS profile has a level to restore: nothing is sent at the run's end */
static void
soft_quiesce(void)
{
	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_backend=soft";
	hakios_backlight_init();
	usleep(100000);
	hakios_backlight_quiesce();
	CHECK(m.sent_n == 0 && m.accesses == 0 && !logged("at the run's end"), "%u sent, %u accesses", m.sent_n, m.accesses);
}

/* the display begins its next frame: what the flush named is in use from here on */
static void
mdp_frame(void)
{
	if (mdp.deaf || !(mdp.reg[0x1f018 / 4] & 1u << 29)) {
		return;
	}
	for (unsigned half = 0; half < 2; half++) {
		if (mdp.reg[(0x1f13c + 4 * half) / 4] & 1u << 4) {
			memcpy(mdp.taken[half], &mdp.reg[(0x106700 + 0x8000 * half) / 4], sizeof(mdp.taken[half]));
		}
		mdp.reg[(0x1f13c + 4 * half) / 4] = 0;
	}
	mdp.reg[0x1f018 / 4] = 0;
	mdp.frames++;
}

static const int64_t colour_none[9] = { COLOUR_ONE, 0, 0, 0, COLOUR_ONE, 0, 0, 0, COLOUR_ONE };
static const int64_t colour_warm[9] = { COLOUR_ONE, 0, 0, 0, COLOUR_ONE * 3 / 4, 0, 0, 0, COLOUR_ONE * 2 / 5 };
static const int64_t colour_warmer[9] = { COLOUR_ONE, 0, 0, 0, COLOUR_ONE / 2, 0, 0, 0, COLOUR_ONE / 4 };

/* what the display makes of white: its three numbers for a colour that goes out stand 12 bytes apart */
static uint32_t
white_out(unsigned half, unsigned out)
{
	const uint32_t *pcc = &mdp.taken[half][4];

	return pcc[out] + pcc[3 + out] + pcc[6 + out];
}

/* one of the phone's own of 2026-12-19: red takes a share of the green and the blue there is */
static void
colour_shares(void)
{
	static const int64_t warm[9] = { COLOUR_ONE * 861 / 1000, COLOUR_ONE * 118 / 1000, COLOUR_ONE * 21 / 1000, 0,
		                         COLOUR_ONE * 757 / 1000, COLOUR_ONE * 3 / 1000, 0, 0, COLOUR_ONE * 511 / 1000 };

	phone("phone-cmd", false);
	boot_args = "backlight=2 bl_level=500";
	hakios_backlight_init();
	settle();
	profile.board = "popsicle";
	CHECK(hakios_display_colour(warm), "warm: %s", log_text);
	mdp_frame();
	for (unsigned half = 0; half < 2; half++) {
		uint32_t red = white_out(half, 0), green = white_out(half, 1), blue = white_out(half, 2);

		CHECK(red >= 0x8000 - 8 && red <= 0x8000, "white keeps all its red: %u", red);
		CHECK(green > 28700 && green < 29100 && blue > 23900 && blue < 24400, "orange, not green: %u %u %u", red, green, blue);
		CHECK(mdp.taken[half][4 + 1] == 0 && mdp.taken[half][4 + 3] > 3000, "green goes into red, red not into green: %u, %u",
		    mdp.taken[half][4 + 3], mdp.taken[half][4 + 1]);
	}
	CHECK(m.errors == 0, "%s", m.error);
}

static void
colour_phone(const char *args)
{
	phone("phone-cmd", false);
	boot_args = args;
	hakios_backlight_init();
	settle();
	profile.board = "popsicle";
}

/* Night Shift: nothing written until a colour is asked for, both halves of the panel alike, and off again */
static void
colour(void)
{
	colour_phone("backlight=2 bl_level=500");
	CHECK(!hakios_display_colour(colour_none) && mdp.writes == 0, "no colour: %u writes", mdp.writes);
	CHECK(hakios_display_colour(colour_warm), "warm: %s", log_text);
	mdp_frame();
	CHECK(mdp.frames == 1 && mdp.taken[0][0] == 1 && mdp.taken[1][0] == 1, "on: %u %u", mdp.taken[0][0], mdp.taken[1][0]);
	CHECK(memcmp(mdp.taken[0], mdp.taken[1], sizeof(mdp.taken[0])) == 0, "both halves the same colour");
	CHECK(mdp.taken[0][4] == 0x8000 && mdp.taken[0][8] < 0x8000 && mdp.taken[0][12] < mdp.taken[0][8] && mdp.taken[0][12] != 0,
	    "red, green, blue: %x %x %x", mdp.taken[0][4], mdp.taken[0][8], mdp.taken[0][12]);
	CHECK(mdp.taken[0][5] == 0 && mdp.taken[0][7] == 0, "no red out of green, no green out of red");
	{
		unsigned before = mdp.writes;

		CHECK(hakios_display_colour(colour_warm) && mdp.writes == before, "the same again: not written again");
		CHECK(!hakios_display_colour((const int64_t[9]){ 0 }) && mdp.writes == before, "a black screen: refused");
	}
	CHECK(hakios_display_colour(colour_warmer), "warmer");
	mdp_frame();
	CHECK(mdp.frames == 2 && mdp.taken[0][12] < 0x5000, "less blue: %x", mdp.taken[0][12]);
	CHECK(hakios_display_colour(colour_none), "off");
	mdp_frame();
	CHECK(mdp.frames == 3 && mdp.taken[0][0] == 0 && mdp.taken[1][0] == 0, "off: %u %u", mdp.taken[0][0], mdp.taken[1][0]);
	CHECK(m.errors == 0, "%s", m.error);
}

/* a display that does not take the change is left alone after it; and nothing at all where the colour is not for */
static void
colour_not_taken(void)
{
	unsigned before;

	colour_phone("backlight=2 bl_level=500");
	mdp.deaf = true;
	CHECK(hakios_display_colour(colour_warm), "asked");
	before = mdp.writes;
	usleep(150000);
	CHECK(!hakios_display_colour(colour_warmer) && mdp.writes == before && logged("left alone from here on"), "%s", log_text);
	mdp.deaf = false;
	CHECK(!hakios_display_colour(colour_warmer) && mdp.writes == before, "left alone for good");
	CHECK(m.errors == 0, "%s", m.error);
}

static void
colour_turned_off(void)
{
	colour_phone("backlight=2 bl_level=500 display_colour=0");
	CHECK(!hakios_display_colour(colour_warm) && mdp.writes == 0, "display_colour=0: %u writes", mdp.writes);
}

static void
colour_other_board(void)
{
	colour_phone("backlight=2 bl_level=500");
	profile.board = "phone-cmd";
	CHECK(!hakios_display_colour(colour_warm) && mdp.writes == 0, "another board: %u writes", mdp.writes);
}

/* ---- frames the display reads itself ---- */

#define FRAME_W         804u
#define FRAME_H         1748u
static uint8_t frame_8bit[(FRAME_H + 4) * 3264] __attribute__((aligned(4096)));
static uint16_t frame_half[(FRAME_H + 4) * 3264] __attribute__((aligned(4096)));

static void
direct_phone(const char *args)
{
	colour_phone(args);
	profile.board = "pandora";
	dd_model.on = true;
	for (unsigned p = 0; p < 2; p++) {
		uint32_t *rec = &mdp.reg[(VIG(p) + 0x1000) / 4];

		rec[0x00 / 4] = 0x237ff;
		rec[0x04 / 4] = 0x03020001;
		rec[0x14 / 4] = 0x0a600262;
		rec[0x18 / 4] = p ? 0x262 : 0;
		rec[0x4c / 4] = 0xfc800000;
		rec[0x5c / 4] = 0x1310;
	}
}

#define SHOWN(p, of)    dd_model.shown[p][(0x1000 + (of)) / 4]

/* where the display finds a byte of a frame, by the tables it was given */
static uint64_t
walk(uint32_t iova)
{
	uint64_t *table = (uint64_t *)(uintptr_t)((uint64_t)dd_model.cb[0x24 / 4] << 32 | dd_model.cb[0x20 / 4]);

	table = (uint64_t *)(uintptr_t)(table[iova >> 30] & 0xfffffffff000ull);
	table = (uint64_t *)(uintptr_t)(table[iova >> 21 & 511] & 0xfffffffff000ull);
	return (table[iova >> 12 & 511] & 0xfffffffff000ull) | (iova & 0xfff);
}

/* 8-bit frames without hdr=: read by the display as before, no format touched, half floats refused */
static void
direct_as_before(void)
{
	direct_phone("backlight=2 bl_level=500");
	CHECK(hakios_dd_show(frame_8bit, FRAME_W, FRAME_H, 3264), "shown: %s", log_text);
	CHECK(SHOWN(0, 0) == 0x237ff && SHOWN(1, 0x4c) != 0xfc800000 && SHOWN(0, 0x5c) == 3264, "%#x %#x", SHOWN(0, 0), SHOWN(1, 0x4c));
	CHECK(walk(SHOWN(0, 0x4c) + 3264 * (FRAME_H - 1)) == (uintptr_t)frame_8bit + 3264 * (FRAME_H - 1), "its last row is found");
	CHECK(!hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528), "no half floats");
	hakios_dd_edr(0x8000);
	hakios_dd_off();
	CHECK(SHOWN(0, 0x4c) == 0xfc800000 && dd_model.format_writes == 0 && dd_slot_tables == 4 && !logged("half"), "%u writes: %s",
	    dd_model.format_writes, log_text);
	CHECK(m.errors == 0, "%s", m.error);
}

/* fb_frameinfo=1: the looks around a flush being taken, and the panel's counter after it; without, neither is there nor read */
static void
direct_times(void)
{
	struct frame_reading r;
	uint64_t from;

	direct_phone("backlight=2 bl_level=500");
	mdp.reg[0x18e288 / 4] = 1u << 20 | 61;
	mdp.reg[0x18e294 / 4] = 2622;
	mdp.reg[0x18e298 / 4] = 2700;
	mdp.reg[0x18e2a0 / 4] = 2650;
	CHECK(hakios_dd_show(frame_8bit, FRAME_W, FRAME_H, 3264), "shown: %s", log_text);
	CHECK(!hakios_dd_reading(true, &r) && !hakios_dd_reading(false, &r) && dd_model.tear_reads == 0, "%u reads", dd_model.tear_reads);
	hakios_dd_times();
	CHECK(!hakios_dd_reading(true, &r) && r.at == 0, "a flush from before it was asked for");
	dd_model.late = 30;
	from = mach_absolute_time();
	CHECK(hakios_dd_show(frame_8bit, FRAME_W, FRAME_H, 3264), "shown: %s", log_text);
	CHECK(hakios_dd_reading(true, &r) && r.flushed >= from && r.before > r.flushed && r.seen > r.before && r.at >= r.seen &&
	    r.at <= mach_absolute_time(), "%llu: %llu %llu %llu %llu", (unsigned long long)from, (unsigned long long)r.flushed,
	    (unsigned long long)r.before, (unsigned long long)r.seen, (unsigned long long)r.at);
	CHECK((r.vsync & 0x7ffff) == 61 && r.init == 2622 && r.start == 2650 && r.count == 2700, "%u %u %u %u", r.vsync, r.init, r.start, r.count);
	CHECK(hakios_dd_reading(false, &r) && r.flushed == 0 && r.seen == 0 && r.at != 0 && r.count == 2700, "the counter alone");
	CHECK(m.errors == 0, "%s", m.error);
}

/* hdr=2: half floats, an 8-bit one between, half floats, and the framebuffer again, each in its own format from its flush on */
static void
half_frames(void)
{
	struct half_block block;
	unsigned writes;

	direct_phone("backlight=2 bl_level=500 hdr=2");
	CHECK(hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528), "shown: %s", log_text);
	half_block(HALF_P3, HALF_FACTOR_ONE, &block);
	for (unsigned p = 0; p < 2; p++) {
		CHECK(SHOWN(p, 0) == 0x337ff && SHOWN(p, 4) == 0x03010002 && SHOWN(p, 0x150) == 0x16 && SHOWN(p, 0x5c) == 6528, "%#x %#x %#x",
		    SHOWN(p, 0), SHOWN(p, 4), SHOWN(p, 0x150));
		CHECK(memcmp(&SHOWN(p, 0x154), block.word, sizeof(block.word)) == 0, "the matrix");
	}
	CHECK(SHOWN(0, 0x154) >> 16 == 0x31ae && (SHOWN(0, 0x178) >> 16) == 0x3c00, "%#x %#x", SHOWN(0, 0x154), SHOWN(0, 0x178));
	for (uint32_t at = 0; at < 6528 * FRAME_H; at += 4096) {
		CHECK(walk(SHOWN(0, 0x4c) + at) == (uintptr_t)frame_half + at, "byte %u", at);
	}
	writes = dd_model.format_writes;
	CHECK(hakios_dd_show_half(frame_half + 4096, FRAME_W, FRAME_H, 6528) && dd_model.format_writes == writes, "the next: format not written again");
	hakios_dd_edr(0x8000);
	CHECK(hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528) && dd_model.format_writes == writes, "hdr=2: no EDR");
	CHECK(hakios_dd_show(frame_8bit, FRAME_W, FRAME_H, 3264) && SHOWN(0, 0) == 0x237ff && SHOWN(1, 4) == 0x03020001 && SHOWN(1, 0x150) == 0,
	    "8 bits: %#x %#x", SHOWN(0, 0), SHOWN(1, 0x150));
	CHECK(hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528) && SHOWN(1, 0) == 0x337ff, "and half floats");
	hakios_dd_off();
	CHECK(SHOWN(0, 0) == 0x237ff && SHOWN(0, 0x150) == 0 && SHOWN(0, 0x4c) == 0xfc800000 && SHOWN(1, 0x5c) == 0x1310, "the framebuffer: %#x %#x",
	    SHOWN(0, 0), SHOWN(0, 0x4c));
	CHECK(m.errors == 0, "%s", m.error);
}

/* idle_scan=1: once a second in the dark only, and as found before the panel is lit, a new picture is given, or the run ends */
static void
scan_slow(void)
{
	direct_phone("backlight=2 bl_level=500");
	tear.on = true;
	tear.vsync = 1u << 20 | 0x1234;
	tear.autorefresh = 1u << 31 | 1;
	CHECK(!hakios_panel_scan_slow(true) && tear.changes == 0, "not while it is lit");
	set("power", 0);
	WAIT_FOR(last_sent() == 0, 1000);
	CHECK(hakios_panel_scan_slow(true) && tear.autorefresh == (1u << 31 | 120) && tear.vsync == (1u << 20 | 0x1234), "%#x %#x",
	    tear.autorefresh, tear.vsync);
	CHECK(!hakios_panel_scan_slow(true), "once");
	set("power", 1);
	WAIT_FOR(last_sent() != 0, 1000);
	CHECK(last_sent() != 0 && tear.autorefresh == (1u << 31 | 1), "%u %#x", last_sent(), tear.autorefresh);
	CHECK(hakios_panel_scan_slow(false) && tear.changes == 4, "nothing left to be put back: %u", tear.changes);
	/* a picture given in the dark: taken at the old pace */
	set("power", 0);
	WAIT_FOR(last_sent() == 0, 1000);
	CHECK(hakios_panel_scan_slow(true), "again");
	CHECK(hakios_dd_show(frame_8bit, FRAME_W, FRAME_H, 3264) && tear.autorefresh == (1u << 31 | 1), "%#x", tear.autorefresh);
	/* the run's end */
	CHECK(hakios_panel_scan_slow(true) && tear.autorefresh == (1u << 31 | 120), "a third time");
	hakios_backlight_quiesce();
	CHECK(tear.autorefresh == (1u << 31 | 1) && tear.vsync == (1u << 20 | 0x1234), "%#x", tear.autorefresh);
	/* an interface that does not send by itself is left alone */
	tear.autorefresh = 0;
	CHECK(!hakios_panel_scan_slow(true) && tear.autorefresh == 0, "left");
	CHECK(m.errors == 0, "%s", m.error);
}

/* hdr=3: iOS's factor in the matrix with the next frame, one that cannot be meant is 1 */
static void
half_edr(void)
{
	struct half_block block;
	int32_t matrix[9];

	direct_phone("backlight=2 bl_level=500 hdr=3");
	CHECK(hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528), "shown: %s", log_text);
	half_block(HALF_P3, HALF_FACTOR_ONE, &block);
	CHECK(memcmp(&SHOWN(1, 0x154), block.word, sizeof(block.word)) == 0, "no factor yet: one");
	hakios_dd_edr(0x8000);
	CHECK(memcmp(&SHOWN(1, 0x154), block.word, sizeof(block.word)) == 0, "not before the next frame");
	CHECK(hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528), "shown");
	half_block(HALF_P3, 0x8000, &block);
	CHECK(memcmp(&SHOWN(0, 0x154), block.word, sizeof(block.word)) == 0 && memcmp(&SHOWN(1, 0x154), block.word, sizeof(block.word)) == 0, "half");
	hakios_dd_half_matrix(matrix);
	CHECK(matrix[0] == half_srgb_to_p3[0] / 2, "the CPU's the same: %d", matrix[0]);
	hakios_dd_edr(0);
	CHECK(hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528), "shown");
	half_block(HALF_P3, HALF_FACTOR_ONE, &block);
	CHECK(memcmp(&SHOWN(0, 0x154), block.word, sizeof(block.word)) == 0, "one again");
	CHECK(m.errors == 0, "%s", m.error);
}

/* hdr_csc=0: the block stays off */
static void
half_raw(void)
{
	direct_phone("backlight=2 bl_level=500 hdr=3 hdr_csc=0");
	hakios_dd_edr(0x8000);
	CHECK(hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528) && SHOWN(0, 0) == 0x337ff && SHOWN(0, 0x150) == 0 && SHOWN(0, 0x154) == 0,
	    "%#x %#x", SHOWN(0, 0), SHOWN(0, 0x150));
	CHECK(m.errors == 0, "%s", m.error);
}

/* refused: the pipes as UEFI left them and shown so, no half floats again, 8-bit frames as before */
static void
refused(const char *why)
{
	unsigned writes;

	CHECK(!hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528) && logged(why), "%s: %s", why, log_text);
	dd_model.forgets = dd_model.faults = dd_model.stops = dd_model.deaf_half = false;
	CHECK(mdp.reg[(VIG(0) + 0x1000) / 4] == 0x237ff && mdp.reg[(VIG(1) + 0x1004) / 4] == 0x03020001 &&
	    mdp.reg[(VIG(1) + 0x104c) / 4] == 0xfc800000 && SHOWN(0, 0) == 0x237ff && SHOWN(0, 0x4c) == 0xfc800000, "back: %#x %#x", SHOWN(0, 0),
	    SHOWN(0, 0x4c));
	writes = dd_model.format_writes;
	CHECK(!hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528) && dd_model.format_writes == writes, "not tried again");
	CHECK(hakios_dd_show(frame_8bit, FRAME_W, FRAME_H, 3264) && SHOWN(0, 0) == 0x237ff && SHOWN(0, 0x5c) == 3264, "8 bits go on");
	CHECK(m.errors == 0, "%s", m.error);
}

static void
half_not_kept(void)
{
	direct_phone("backlight=2 bl_level=500 hdr=2");
	CHECK(hakios_dd_show(frame_8bit, FRAME_W, FRAME_H, 3264), "8 bits first");
	dd_model.forgets = true;
	refused("did not keep");
}

static void
half_faults(void)
{
	direct_phone("backlight=2 bl_level=500 hdr=2");
	dd_model.faults = true;
	refused("SMMU faulted");
}

static void
half_stops(void)
{
	direct_phone("backlight=2 bl_level=500 hdr=2");
	dd_model.stops = true;
	refused("frames stopped");
}

static void
half_flush_not_taken(void)
{
	direct_phone("backlight=2 bl_level=500 hdr=2");
	dd_model.deaf_half = true;
	refused("flush was not taken");
}

static void
half_other_format(void)
{
	direct_phone("backlight=2 bl_level=500 hdr=2");
	mdp.reg[(VIG(1) + 0x1000) / 4] = 0x277ff;
	CHECK(!hakios_dd_show_half(frame_half, FRAME_W, FRAME_H, 6528) && logged("not the format that was expected"), "%s", log_text);
	CHECK(dd_model.format_writes == 0 && dd_model.flushes == 0, "nothing written");
	CHECK(m.errors == 0, "%s", m.error);
}

/* ---- display-space layer composition (comp_core.h + hakios_dd_show ping-pong) ---- */

static uint32_t
ref_over(uint32_t s, uint32_t d)
{
	uint32_t a = s >> 24, k = 255u - a;

	if (a == 255u) {
		return s;
	}
	if (a == 0u && (s & 0xffffffu) == 0u) {
		return d;
	}
	uint32_t rb = (s & 0xff00ffu) + ((((d & 0xff00ffu) * k + 0x800080u) >> 8) & 0xff00ffu);
	uint32_t ga = ((s >> 8) & 0xff00ffu) + (((((d >> 8) & 0xff00ffu) * k + 0x800080u) >> 8) & 0xff00ffu);

	return (rb & 0xff00ffu) | ((ga & 0xff00ffu) << 8);
}

/* Bit-exact match with over() for every alpha 0..255, additive alpha=0, tails, and opaque never reads bot. */
static void
comp_blend_exact(void)
{
	uint32_t bot[320], top[320], out[320];

	for (unsigned i = 0; i < 320; i++) {
		bot[i] = 0xff000000u | ((i * 37u & 0xffu) << 16) | ((i * 73u & 0xffu) << 8) | (i * 19u & 0xffu);
		if (i < 16) {
			top[i] = 0u;                                    /* all-transparent 4-px blocks */
		} else if (i < 32) {
			top[i] = 0xff000000u | (i << 16) | (i << 8) | i;/* all-opaque 4-px blocks */
		} else if (i < 40) {
			top[i] = 0x00102030u;                           /* additive premultiplied alpha=0, non-zero RGB */
		} else if (i < 296) {
			uint32_t a = i - 40u;                           /* every alpha 0..255 */
			uint32_t r = a * 200u / 255u, g = a * 100u / 255u, b = a * 50u / 255u;

			top[i] = (a << 24) | (r << 16) | (g << 8) | b;
		} else {
			top[i] = (i & 1u) ? 0u : 0xff112233u;           /* mixed block */
		}
	}
	const uint32_t lengths[] = { 1, 2, 3, 4, 5, 7, 15, 31, 319, 320 };

	for (unsigned neon = 0; neon < 2; neon++) {
		for (unsigned li = 0; li < sizeof(lengths) / sizeof(lengths[0]); li++) {
			uint32_t n = lengths[li];
			struct comp_stats st = { 0, 0, 0 };

			memset(out, 0xaa, sizeof(out));
			comp_blend_row(out, bot, top, n, neon != 0, &st);
			CHECK(st.px_opaque + st.px_transparent + st.px_blended == n, "counts sum %llu != %u",
			    (unsigned long long)(st.px_opaque + st.px_transparent + st.px_blended), n);
			for (uint32_t i = 0; i < n; i++) {
				uint32_t want = ref_over(top[i], bot[i]);

				CHECK(out[i] == want, "neon=%u n=%u i=%u: got %#x want %#x (top %#x bot %#x)",
				    neon, n, i, out[i], want, top[i], bot[i]);
			}
		}
	}
	/* All-opaque row with bot == NULL: proves the opaque fast path never reads bottom memory. */
	{
		uint32_t opaque_top[19], opaque_out[19];
		struct comp_stats st = { 0, 0, 0 };

		for (unsigned i = 0; i < 19; i++) {
			opaque_top[i] = 0xff000000u | (i * 0x010203u);
		}
		comp_blend_row(opaque_out, NULL, opaque_top, 19, true, &st);
		CHECK(memcmp(opaque_out, opaque_top, sizeof(opaque_top)) == 0 && st.px_opaque == 19 &&
		    st.px_transparent == 0 && st.px_blended == 0, "opaque fast path touched bot or miscounted");
	}
}

/* Sub-rect bottom (Weather 660x660 -> 72,885 inside 804 wide) and sub-rect top overlays. */
static void
comp_subrects(void)
{
	uint32_t bot[FRAME_W], top[FRAME_W], out[FRAME_W];
	struct comp_stats st = { 0, 0, 0 };

	for (uint32_t x = 0; x < FRAME_W; x++) {
		bot[x] = 0xff102030u + x;
		top[x] = (x >= 100u && x < 700u) ? 0u : 0xffaa5500u;
	}
	comp_blend_row_bot_subrect(out, bot, 72u, 732u, top, FRAME_W, true, &st);
	for (uint32_t x = 0; x < FRAME_W; x++) {
		uint32_t want = (x >= 72u && x < 732u) ? ref_over(top[x], bot[x - 72u]) : top[x];

		CHECK(out[x] == want, "bot subrect x=%u: %#x != %#x", x, out[x], want);
	}
	CHECK(st.px_opaque + st.px_transparent + st.px_blended == FRAME_W, "bot subrect stats");

	/* Row outside bottom vertical span: copies top verbatim. */
	memset(&st, 0, sizeof(st));
	comp_blend_row_bot_subrect(out, NULL, 72u, 732u, top, FRAME_W, true, &st);
	CHECK(memcmp(out, top, sizeof(top)) == 0 && st.px_opaque == FRAME_W, "outside bot span");

	/* Top sub-rect [100, 305) over full-screen bottom. */
	memset(&st, 0, sizeof(st));
	uint32_t sub_top[205];
	for (uint32_t i = 0; i < 205; i++) {
		sub_top[i] = (i < 50u) ? 0x80402010u : (i < 150u) ? 0xff00ff00u : 0u;
	}
	comp_blend_row_top_subrect(out, bot, sub_top, 100u, 305u, FRAME_W, true, &st);
	for (uint32_t x = 0; x < FRAME_W; x++) {
		uint32_t want = (x >= 100u && x < 305u) ? ref_over(sub_top[x - 100u], bot[x]) : bot[x];

		CHECK(out[x] == want, "top subrect x=%u: %#x != %#x", x, out[x], want);
	}
	CHECK(st.px_opaque + st.px_transparent + st.px_blended == FRAME_W, "top subrect stats");
}

/* Display-space YCbCr 420f/420v + BGRA: opaque skips YUV, transparent outputs exact BT.601 RGB, translucent blends. */
static void
comp_yuv_over(void)
{
	struct comp_yuv_tables full, video;
	uint8_t yl[32], cl[32];
	uint32_t col_map[64], top[64], out[64];
	struct comp_stats st = { 0, 0, 0 };

	comp_yuv_init(&full, false);
	comp_yuv_init(&video, true);
	for (unsigned i = 0; i < 32; i++) {
		yl[i] = (uint8_t)(16u + i * 7u);
		cl[i] = (i & 1u) ? 160u : 100u;         /* Cb=100, Cr=160 */
	}
	for (unsigned x = 0; x < 64; x++) {
		uint32_t lx = x / 2u;
		uint32_t c2 = (lx / 2u) * 2u;

		col_map[x] = lx | (c2 << 16);
		if (x < 16u || x >= 48u) {
			top[x] = 0xff123456u;           /* opaque bars outside/over video */
		} else if (x < 40u) {
			top[x] = 0u;                    /* transparent video hole */
		} else {
			top[x] = 0x80402010u;           /* translucent subtitle/control */
		}
	}
	comp_blend_yuv_row(out, &full, yl, cl, col_map, 8u, 56u, top, 64u, &st);
	CHECK(st.px_opaque == 32u && st.px_transparent == 24u && st.px_blended == 8u,
	    "420f counts: %llu %llu %llu", (unsigned long long)st.px_opaque, (unsigned long long)st.px_transparent,
	    (unsigned long long)st.px_blended);
	for (unsigned x = 0; x < 64; x++) {
		uint32_t want;

		if (x < 16u || x >= 48u) {
			want = 0xff123456u;
		} else {
			uint32_t yuv_px = comp_yuv_pixel(&full, yl, cl, col_map[x]);
			want = top[x] == 0u ? yuv_px : ref_over(top[x], yuv_px);
		}
		CHECK(out[x] == want, "420f x=%u: %#x != %#x", x, out[x], want);
	}
	/* Standalone video-range 420v without top layer: black margins, YUV inside [8, 56). */
	memset(&st, 0, sizeof(st));
	comp_blend_yuv_row(out, &video, yl, cl, col_map, 8u, 56u, NULL, 64u, &st);
	for (unsigned x = 0; x < 64; x++) {
		uint32_t want = (x >= 8u && x < 56u) ? comp_yuv_pixel(&video, yl, cl, col_map[x]) : 0xff000000u;

		CHECK(out[x] == want, "420v solo x=%u: %#x != %#x", x, out[x], want);
	}
}

static uint8_t comp_buf2[(FRAME_H + 4) * 3264] __attribute__((aligned(4096)));

/* End-to-end ping-pong through backlight.c's real hakios_dd_show() + SMMU model: 0 remaps after warmup. */
static void
comp_dd_pingpong(void)
{
	uint8_t *bufs[2] = { frame_8bit, comp_buf2 };
	uint32_t bot_row[FRAME_W], top_row[FRAME_W];
	struct comp_stats st = { 0, 0, 0 };
	unsigned remaps_after_warmup;

	direct_phone("backlight=2 bl_level=500");
	for (uint32_t x = 0; x < FRAME_W; x++) {
		bot_row[x] = 0xff224466u;
		top_row[x] = (x < 60u || x >= FRAME_W - 60u) ? 0xff111111u : 0u;
	}
	for (unsigned frame = 0; frame < 6; frame++) {
		uint8_t *dst = bufs[frame & 1u];

		for (uint32_t y = 0; y < FRAME_H; y++) {
			comp_blend_row((uint32_t *)(dst + (size_t)y * 3264u), bot_row, top_row, FRAME_W, true, &st);
		}
		CHECK(hakios_dd_show(dst, FRAME_W, FRAME_H, 3264u), "frame %u shown: %s", frame, log_text);
		CHECK(SHOWN(0, 0x5c) == 3264u && SHOWN(0, 0) == 0x237ff, "frame %u pipe regs", frame);
		CHECK(walk(SHOWN(0, 0x4c)) == (uintptr_t)dst, "frame %u row 0 mapped", frame);
		CHECK(walk(SHOWN(0, 0x4c) + 3264u * (FRAME_H - 1u)) == (uintptr_t)dst + 3264u * (FRAME_H - 1u),
		    "frame %u last row mapped", frame);
		if (frame == 1) {
			remaps_after_warmup = dd.remaps;
		} else if (frame > 1) {
			CHECK(dd.remaps == remaps_after_warmup, "frame %u remapped (%u != %u)", frame, dd.remaps, remaps_after_warmup);
		}
	}
	CHECK(st.px_blended == 0 && st.px_opaque > 0 && st.px_transparent > 0, "pingpong skipped all blending");
	hakios_dd_off();
	CHECK(SHOWN(0, 0x4c) == 0xfc800000 && m.errors == 0, "clean fallback to UEFI framebuffer: %s", m.error);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "command_panel", command_panel }, { "setup_put_back", setup_put_back }, { "controller_not_usable", controller_not_usable },
		{ "controller_2_2", controller_2_2 }, { "controller_2_1", controller_2_1 },
		{ "controller_off", controller_off }, { "panel_of_the_other_mode", panel_of_the_other_mode }, { "video_panel", video_panel }, { "look_only", look_only }, { "look_only_clocks_off", look_only_clocks_off },
		{ "off_by_default", off_by_default }, { "display_unpowered", display_unpowered },
		{ "deaf_controller", deaf_controller }, { "one_command_lost", one_command_lost },
		{ "lit_again_after_a_failed_send", lit_again_after_a_failed_send }, { "dark_once_told", dark_once_told },
		{ "quiesce_after_broken", quiesce_after_broken }, { "controller_error", controller_error },
		{ "soft_unknown_board", soft_unknown_board }, { "asked_just_before_it_sleeps", asked_just_before_it_sleeps }, { "automatic", automatic_brightness },
		{ "smooth_brightness", smooth_brightness },
		{ "display_power", display_power }, { "soft_power", soft_power },
		{ "backend_from_boot_arg", backend_from_boot_arg }, { "incomplete_profile", incomplete_profile }, { "no_controller", no_controller },
		{ "no_range", no_range }, { "lowest_is_dark", lowest_is_dark }, { "one_byte_too_few", one_byte_too_few },
		{ "least_significant_first", least_significant_first }, { "held_by_the_thermal_cap", held_by_the_thermal_cap },
		{ "automatic_from_boot_arg", automatic_from_boot_arg }, { "soft_quiesce", soft_quiesce },
		{ "colour", colour }, { "colour_shares", colour_shares }, { "colour_not_taken", colour_not_taken }, { "colour_turned_off", colour_turned_off },
		{ "colour_other_board", colour_other_board },
		{ "direct_as_before", direct_as_before }, { "direct_times", direct_times }, { "half_frames", half_frames }, { "scan_slow", scan_slow }, { "half_edr", half_edr }, { "half_raw", half_raw },
		{ "half_not_kept", half_not_kept }, { "half_faults", half_faults }, { "half_stops", half_stops },
		{ "half_flush_not_taken", half_flush_not_taken }, { "half_other_format", half_other_format },
		{ "comp_blend_exact", comp_blend_exact }, { "comp_subrects", comp_subrects },
		{ "comp_yuv_over", comp_yuv_over }, { "comp_dd_pingpong", comp_dd_pingpong },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			printf("%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			if (failures && !getenv("BL_VERBOSE")) {
				fputs(log_text, stdout);
			}
			return failures != 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
