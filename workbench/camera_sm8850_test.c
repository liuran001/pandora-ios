/*
 * The SM8850 phones' camera driver itself (drivers/board/camera_sm8850.c), run as a host program against a model of what
 * it reaches: the pins with a sensor on an I2C bus of them, RPMh's sequencer and command database, GCC, the MCLKs'
 * controller, camcc, the SMMU, and the camera's own blocks (CPAS, CSID-lite, IFE-lite, CSIPHY, CAMNOC).
 *
 * The model's one hard rule is the phone's: a block touched without its clock or its power never answers, and the phone is
 * gone (the watchdog resets it, the log is lost). Here such an access ends the scenario at once, with its address.
 *
 *   camera_sm8850_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <signal.h>
#include <unistd.h>

#include "fakekernel.h"

typedef uint64_t addr64_t;
typedef int lck_grp_t;
#define LCK_GRP_ATTR_NULL       NULL
#define LCK_ATTR_NULL           NULL
static lck_grp_t *lck_grp_alloc_init(const char *name __unused, void *attr __unused) { return NULL; }

static lck_mtx_t *
lck_mtx_alloc_init(lck_grp_t *group __unused, void *attr __unused)
{
	static lck_mtx_t made = { PTHREAD_MUTEX_INITIALIZER };

	return &made;
}

/* the log, whole (the fake kernel's keeps 64 KB) */
static char text[1 << 22];
static size_t text_length;
static pthread_mutex_t text_lock = PTHREAD_MUTEX_INITIALIZER;

void
test_log(const char *line)
{
	pthread_mutex_lock(&text_lock);
	for (; *line != 0 && text_length + 1 < sizeof(text); line++) {
		text[text_length++] = *line;
	}
	pthread_mutex_unlock(&text_lock);
}

static bool
told(const char *what)
{
	bool found;

	pthread_mutex_lock(&text_lock);
	found = strstr(text, what) != NULL;
	pthread_mutex_unlock(&text_lock);
	return found;
}

static unsigned
times_told(const char *what)
{
	unsigned n = 0;

	pthread_mutex_lock(&text_lock);
	for (const char *at = text; (at = strstr(at, what)) != NULL; at += strlen(what)) {
		n++;
	}
	pthread_mutex_unlock(&text_lock);
	return n;
}

/* a sleep on a channel: a short one; one with a time is over every 50th (50 ms for the driver's second) */
static int
test_msleep(void *channel __unused, struct fake_lock *lock, int priority __unused, const char *why __unused, struct timespec *time)
{
	static __thread unsigned count;

	pthread_mutex_unlock(&lock->mutex);
	usleep(1000);
	pthread_mutex_lock(&lock->mutex);
	return time != NULL && ++count % 50 == 0 ? EWOULDBLOCK : 0;
}

void flush_dcache64(addr64_t address __unused, unsigned count __unused, int phys __unused) { }
uint64_t kvtophys(vm_offset_t va) { return va; }
struct fake_lock hakios_rsc_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_mm_lock = { PTHREAD_MUTEX_INITIALIZER };

/* touch's level-2 table, which the camera's slots are put into */
static uint64_t shared_slots[512];
static unsigned slots_shared, slots_taken_back;
#define BANK            5u

bool
hakios_touch_smmu_share(uint64_t iova, uint64_t l3, uint32_t *bank)
{
	shared_slots[iova >> 21 & 0x1ff] = l3;
	if (l3 != 0) {
		slots_shared++;
	} else {
		slots_taken_back++;
	}
	*bank = BANK;
	return true;
}

static uint8_t database[0x20000 + 64] __attribute__((aligned(16)));

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	return phys == 0x81c60000UL ? (vm_offset_t)database : phys;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wdiscarded-qualifiers"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wsign-compare"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define loader_log_line test_log
#define msleep          test_msleep
#include "board/camera_sm8850.c"
struct hakios_mm_votes hakios_mm_votes;
#undef printf
#undef msleep

static bool pandora = true;
bool hakios_board_has(uint32_t feature) { return feature == HAKIOS_HAS_CAMERA_SM8850; }
bool hakios_board_named(const char *name) { return strcmp(name, pandora ? "pandora" : "popsicle") == 0; }

static unsigned failures;
#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "  line %d: %s: ", __LINE__, #cond); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
	} \
} while (0)
#define WAIT_FOR(cond, ms_) do { \
	for (unsigned waited_ = 0; !(cond) && waited_ < (ms_); waited_++) { \
		usleep(1000); \
	} \
} while (0)

/* ---- the model ------------------------------------------------------------------------------------------------- */

static pthread_mutex_t bus = PTHREAD_MUTEX_INITIALIZER;

#define CELLS           65536
static struct { vm_offset_t address; uint32_t value; } cells[CELLS];

static uint32_t *
cell(vm_offset_t address)
{
	unsigned at = (unsigned)((address >> 2) * 2654435761u) % CELLS;

	while (cells[at].address != 0 && cells[at].address != address) {
		at = (at + 1) % CELLS;
	}
	cells[at].address = address;
	return &cells[at].value;
}

static void __attribute__((noreturn))
phone_gone(vm_offset_t address, const char *why)
{
	fprintf(stderr, "  THE PHONE IS GONE: %#lx touched, %s\n  the last of the log:\n", (unsigned long)address, why);
	fprintf(stderr, "%s\n", text + (text_length > 700 ? text_length - 700 : 0));
	_exit(1);
}

/* what a scenario breaks */
static uint32_t dead_branch;            /* this branch (its register's address) never comes on, or goes off */
static bool gdsc_dead, noc_refuses, sensor_absent, clock_held, frames_stop;
static unsigned refuse_from;            /* the sensor acknowledges no write from this one on (0: all) */
static uint32_t smmu_fsr;
static uint64_t smmu_far;
static unsigned camnoc_reads;
static void (*at_write)(unsigned count);

static bool
runs(vm_offset_t branch)
{
	return (*cell(branch) & 1) && branch != dead_branch;
}

static bool
gdsc_on(void)
{
	return !gdsc_dead && !(*cell(CAMCC_PHYS + TITAN_TOP_GDSCR) & 1);
}

/* RPMh */
static struct { uint32_t address, data; } votes[4096];
static unsigned vote_count;
static uint32_t rsc_done;

/* the sensor on whatever pins the driver drives now */
static struct {
	bool was_sda, was_scl, low, active, reading, first;
	unsigned bit, header;
	uint8_t shift, out;
	uint16_t reg;
	bool streams;
	unsigned writes, bytes, starts;
	uint64_t next_frame;
} dev = { .was_sda = true, .was_scl = true };

static uint32_t fifo[64], consumed;
static unsigned fifo_in, fifo_out, most_queued;

static bool
soc_low(unsigned n)
{
	return (*cell(TLMM_PHYS + 0x1000UL * n) & CFG_OUTPUT) && !(*cell(TLMM_PHYS + 0x1000UL * n + 4) & 2);
}

static bool
sensor_alive(void)
{
	const struct sensor *s = cur->s;

	return !sensor_absent && (*cell(TLMM_PHYS + 0x1000UL * s->reset + 4) & 2) && (*cell(MCLKCC_PHYS + MCLK_CBCR(s->mclk)) & 1);
}

static void
i2c_byte(uint8_t byte)
{
	if (dev.first) {
		dev.first = false;
		dev.reading = byte & 1;
		dev.active = sensor_alive() && byte >> 1 == cur->s->address;
		dev.header = 0;
	} else if (dev.header < 2) {
		dev.reg = (uint16_t)(dev.header++ ? (dev.reg & 0xff00) | byte : byte << 8);
	} else {
		if (dev.header == 2) {
			dev.header++;
			dev.writes++;
			if (at_write != NULL) {
				at_write(dev.writes);
			}
		}
		if (dev.reg == 0x0100) {
			dev.streams = byte == 1;
			dev.next_frame = mach_absolute_time() + 5 * NSEC_PER_MSEC;
		}
		dev.reg++;
		dev.bytes++;
	}
	if (refuse_from != 0 && dev.writes >= refuse_from) {
		dev.active = false;
	}
	dev.low = dev.active;
}

static void
i2c_lines(void)
{
	bool scl = !soc_low(scl_pin) && !clock_held, sda = !soc_low(sda_pin) && !dev.low;

	if (scl && dev.was_scl && dev.was_sda && !sda) {
		dev.starts++;
		dev.active = dev.first = true;
		dev.reading = dev.low = false;
		dev.bit = 0;
	} else if (scl && dev.was_scl && !dev.was_sda && sda) {
		dev.active = dev.low = false;
	} else if (scl && !dev.was_scl && dev.active) {
		if (dev.bit < 8 && !dev.reading) {
			dev.shift = (uint8_t)(dev.shift << 1 | sda);
		}
		dev.bit++;
	} else if (!scl && dev.was_scl && dev.active) {
		if (dev.bit == 8 && (!dev.reading || dev.first)) {
			i2c_byte(dev.shift);
			dev.out = (uint8_t)(cur->id >> 8);
		} else if (dev.bit == 9) {
			dev.bit = 0;
			dev.low = false;
			if (dev.reading) {
				dev.low = !(dev.out & 0x80);
			}
		} else if (dev.reading && dev.bit < 8) {
			dev.low = !(dev.out >> (7 - dev.bit) & 1);
		} else if (dev.reading && dev.bit == 8) {
			dev.low = false;
			dev.out = (uint8_t)cur->id;
		}
	}
	dev.was_scl = scl;
	dev.was_sda = !soc_low(sda_pin) && !dev.low;
}

#define IN(address, base, size) ((address) >= (base) && (address) < (base) + (size))

/* the camera's blocks, each with what it needs to answer at all */
static void
reachable(vm_offset_t a)
{
	if (IN(a, CAMCC_PHYS, CAMCC_SIZE)) {
		if (!runs(GCC_PHYS + GCC_CAMERA_AHB)) {
			phone_gone(a, "camcc without GCC's camera_ahb");
		}
	} else if (IN(a, MCLKCC_PHYS, MCLKCC_SIZE)) {
		if (!runs(GCC_PHYS + GCC_CAM_BIST_MCLK_AHB)) {
			phone_gone(a, "the MCLKs' controller without its bus clock");
		}
	} else if (IN(a, 0x09000000UL, 0x560000UL)) {
		static const uint32_t phy_clocks[5] = { 0x2001c, 0x20040, 0x20060, 0x20080, 0x200a0 };

		if (!runs(GCC_PHYS + GCC_CAMERA_AHB) || !gdsc_on()) {
			phone_gone(a, "a camera block without its bus clock or power domain");
		}
		for (unsigned i = 0; i < sizeof(path_branches) / sizeof(path_branches[0]); i++) {
			if (!runs(CAMCC_PHYS + path_branches[i].off)) {
				phone_gone(a, path_branches[i].name);
			}
		}
		if (IN(a, CAMNOC_RT_PHYS, 0x10000UL)) {
			camnoc_reads++;
			if (!runs(CAMCC_PHYS + 0x212f8) || noc_refuses) {
				phone_gone(a, "the CAMNOC before it accepts");
			}
		}
		if (IN(a, CSIPHY0_PHYS, 5 * CSIPHY_SIZE) && !runs(CAMCC_PHYS + phy_clocks[(a - CSIPHY0_PHYS) / CSIPHY_SIZE])) {
			phone_gone(a, "a CSIPHY without its clock");
		}
		if (IN(a, TPG_PHYS, 0x1000UL) && level != 3 && level != 4) {
			phone_gone(a, "the test pattern generator, which this level has no use for");
		}
	} else if (!IN(a, TLMM_PHYS, TLMM_SIZE) && !IN(a, GCC_PHYS, GCC_SIZE) && !IN(a, RSC_PHYS, RSC_SIZE) &&
	    !IN(a, CAM_SMMU_PHYS, 0x200000UL)) {
		phone_gone(a, "where the model has nothing");
	}
}

/* camcc's roots and MCLKs' (an update taken at once) and its branches (bit 31: off) */
static bool
is_root(vm_offset_t a)
{
	static const uint32_t phy_timers[5] = { 0x20000, 0x20024, 0x20044, 0x20064, 0x20084 };

	for (unsigned i = 0; i < sizeof(path_rcgs) / sizeof(path_rcgs[0]); i++) {
		if (a == CAMCC_PHYS + path_rcgs[i].off) {
			return true;
		}
	}
	for (unsigned i = 0; i < 8; i++) {
		if ((i < 5 && a == CAMCC_PHYS + phy_timers[i]) || a == MCLKCC_PHYS + MCLK_CMD(i)) {
			return true;
		}
	}
	return false;
}

static bool
is_branch(vm_offset_t a)
{
	static const uint32_t others[] = { 0x21398, 0x21390, 0x21364, 0x21368, 0x212f8, 0x21330, 0x20018, 0x2003c, 0x2005c, 0x2007c,
		                           0x2009c, 0x2001c, 0x20040, 0x20060, 0x20080, 0x200a0 };

	if (IN(a, GCC_PHYS, GCC_SIZE)) {
		return true;
	}
	for (unsigned i = 0; i < 8; i++) {
		if (a == MCLKCC_PHYS + MCLK_CBCR(i)) {
			return true;
		}
	}
	for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		if (a == CAMCC_PHYS + others[i]) {
			return true;
		}
	}
	for (unsigned i = 0; i < sizeof(path_branches) / sizeof(path_branches[0]); i++) {
		if (a == CAMCC_PHYS + path_branches[i].off) {
			return true;
		}
	}
	return false;
}

static uint32_t
model_rd(vm_offset_t a)
{
	uint32_t v = *cell(a);

	if (is_branch(a)) {
		return (v & 0x7fffffff) | (runs(a) ? 0 : 1u << 31);
	} else if (IN(a, TLMM_PHYS, TLMM_SIZE) && (a & 0xfff) == 4) {
		unsigned n = (unsigned)((a - TLMM_PHYS) / 0x1000);

		return n == sda_pin ? dev.was_sda : n == scl_pin ? dev.was_scl : (v >> 1 & 1);
	} else if (a == CAMCC_PHYS + TITAN_TOP_CFG_GDSCR) {
		return gdsc_on() ? 1u << 16 : 0;
	} else if (a == CAMCC_PHYS + PLL_MODE) {
		return (v & 0x7fffffff) | (*cell(CAMCC_PHYS + PLL_OPMODE) & 1) << 31;
	} else if (a == CSID_LITE_PHYS + CSID_TOP_IRQ_STATUS) {
		return 1;
	} else if (a == CPAS_PHYS + 0xf0) {
		return !noc_refuses;
	} else if (a == CPAS_PHYS + 0xf8 || a == CPAS_PHYS + 0x12c) {
		return 1;
	} else if (IN(a, CSIPHY0_PHYS, 5 * CSIPHY_SIZE) && (a - CSIPHY0_PHYS) % CSIPHY_SIZE == PHY_REFGEN_STATUS) {
		return 1u << 7;
	} else if (a == RSC_PHYS + 0xd00 + TCS_STATUS) {
		return 1;
	} else if (a == RSC_PHYS + 0xd00 + TCS_IRQ_STATUS) {
		return rsc_done;
	} else if (a == CAM_SMMU_PHYS + 0x20) {
		return 64;
	} else if (IN(a, CAM_SMMU_PHYS + 0xc00, 4 * 64) && v == 0) {
		return 2u << 16;
	} else if (a == CAM_SMMU_PHYS + (128 + BANK) * 0x1000UL + 0x58) {
		return smmu_fsr;
	} else if (a == CAM_SMMU_PHYS + (128 + BANK) * 0x1000UL + 0x60) {
		return (uint32_t)smmu_far;
	} else if (a == CSID_LITE_PHYS + IFE_WM0 + WM_ADDR_STATUS_0) {
		if (dev.streams && !frames_stop && mach_absolute_time() >= dev.next_frame && fifo_out != fifo_in) {
			consumed = fifo[fifo_out++ % 64];
			dev.next_frame = mach_absolute_time() + 5 * NSEC_PER_MSEC;
			CHECK(shared_slots[(uint64_t)consumed << 8 >> 21 & 0x1ff] != 0, "a frame to %#x, which is not mapped", consumed);
		}
		return consumed;
	}
	return v;
}

static void
model_wr(vm_offset_t a, uint32_t v)
{
	if (a == CAM_SMMU_PHYS + (128 + BANK) * 0x1000UL + 0x58) {
		return;                         /* (a fault that comes again and again) */
	}
	*cell(a) = is_root(a) ? v & ~1u : v;
	if (IN(a, TLMM_PHYS, TLMM_SIZE)) {
		unsigned n = (unsigned)((a - TLMM_PHYS) / 0x1000);

		if ((a & 0xfff) == 0 && (n == sda_pin || n == scl_pin)) {
			i2c_lines();
		}
		if (n == cur->s->reset && !sensor_alive()) {
			dev.streams = false;
		}
	} else if (a == RSC_PHYS + 0xd00 + TCS_IRQ_CLEAR) {
		rsc_done &= ~v;
	} else if (a == RSC_PHYS + 0xd00 + TCS_CONTROL && (v & TCS_CONTROL_TRIGGER)) {
		for (unsigned c = 0; c < 16; c++) {
			if ((*cell(RSC_PHYS + 0xd00 + TCS_CMD_ENABLE) >> c & 1) && vote_count < 4096) {
				votes[vote_count].address = *cell(RSC_PHYS + 0xd00 + TCS_CMD_ADDR(c));
				votes[vote_count++].data = *cell(RSC_PHYS + 0xd00 + TCS_CMD_DATA(c));
			}
		}
		rsc_done |= 1;
	} else if (a == CSID_LITE_PHYS + IFE_WM0 + WM_IMAGE_ADDR) {
		fifo[fifo_in++ % 64] = v;
		most_queued = MAX(most_queued, fifo_in - fifo_out);
	} else if (a == CSID_LITE_PHYS + CSID_RESET_CMD) {
		fifo_in = fifo_out = 0;
		consumed = 0;
	}
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t v;

	pthread_mutex_lock(&bus);
	reachable(address);
	v = model_rd(address);
	pthread_mutex_unlock(&bus);
	return v;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	pthread_mutex_lock(&bus);
	reachable(address);
	model_wr(address, value);
	pthread_mutex_unlock(&bus);
}

/* the command database: each name's address is 0x1000 times its place, from 1 */
static const char *const names[] = { "B2B_E0", "B1B_E0", "L14B_E0", "L3M_E1", "L5M_E1", "L1M_E1", "L7M_E1", "L6M_E1", "L2M_E1", "L2B_E0",
	                             "L1F_E0", "L18B_E0", "L16B_E0", "L4M_E1", "L9B_E0", "L1D_E0", "L3D_E0", "L3I_E0", "xo.lvl",
	                             "mmcx.lvl", "mxc.lvl", "MM0", "MM1", "SH0", "MC0" };
#define NAMES           (sizeof(names) / sizeof(names[0]))

static uint32_t
address_of(const char *name)
{
	for (unsigned i = 0; i < NAMES; i++) {
		if (strcmp(names[i], name) == 0) {
			return 0x1000 * (i + 1);
		}
	}
	return 0;
}

static void
database_made(void)
{
	struct cmd_db_header *db = (struct cmd_db_header *)database;
	struct cmd_db_entry *entry = (struct cmd_db_entry *)db->data;
	static const uint16_t levels[] = { 0, 64, 128, 192, 256, 320 };
	static const uint8_t bcm[] = { 0x40, 0x42, 0x0f, 0, 4, 0, 0, 0 };       /* unit 1000000, width 4 */

	db->magic[0] = 0xdb;
	db->magic[1] = 0x30;
	db->magic[2] = 0x03;
	db->magic[3] = 0x0c;
	db->slave[0] = (struct cmd_db_slave){ .id = 3, .header_offset = 0, .data_offset = 0x1000, .count = NAMES };
	memcpy(db->data + 0x1000, levels, sizeof(levels));
	memcpy(db->data + 0x1100, bcm, sizeof(bcm));
	for (unsigned i = 0; i < NAMES; i++) {
		bool rail = strstr(names[i], ".lvl") != NULL, regulator = strchr(names[i], '_') != NULL;

		memcpy(entry[i].id, names[i], strlen(names[i]));
		entry[i].address = 0x1000 * (i + 1);
		entry[i].length = regulator ? 0 : rail ? sizeof(levels) : sizeof(bcm);
		entry[i].offset = rail ? 0 : 0x100;
	}
}

/* ---- the scenarios ------------------------------------------------------------------------------------------------ */

#define NODE            "hakios-camera"
static uint8_t frame[sizeof(struct hakios_camera_frame) + 4096 * 5 / 4 * 3072];

/* the driver started with those boot-args on top of what every scenario has; GCC's camera clocks off, as a boot loader may leave them */
static void
start(const char *args)
{
	static char line_[400];

	database_made();
	*cell(CAMCC_PHYS + TITAN_TOP_GDSCR) = 1;                /* collapsed */
	*cell(CPAS_PHYS + CPAS_AON_CAM_SEL0) = *cell(CPAS_PHYS + CPAS_AON_CAM_SEL1) = 0x101;
	snprintf(line_, sizeof(line_), "touchscreen=1 cam8_delay=0 cam8_i2c_us=1 %s", args);
	boot_args = line_;
	fake_delay_divisor = 1000;
	hakios_cam8_init();
}

static int
command(uint32_t what, uint32_t a, uint32_t b)
{
	struct hakios_camera_command c = { .command = what, .a = a, .b = b };

	return fake_dev_write(NODE, &c, sizeof(c));
}

/* a whole frame of that sensor, within so many tries of a read */
static bool
frame_of(uint32_t sensor, unsigned tries)
{
	const struct hakios_camera_frame *f = (const void *)frame;

	while (tries-- > 0) {
		int error = fake_dev_read(NODE, frame, sizeof(frame));

		if (error == 0 && f->sensor == sensor) {
			return f->width == 4096 && f->height == 3072 && f->stride == 5120;
		}
		if (error != 0 && error != EAGAIN) {
			return false;
		}
	}
	return false;
}

/* no regulator was ever asked for more than the driver's own tables say */
static void
voltages(void)
{
	static const struct { const char *name; uint32_t most; } said[] = {
		{ "B2B_E0", 3296 }, { "L14B_E0", 2800 }, { "L3M_E1", 2800 }, { "L5M_E1", 1800 }, { "L1M_E1", 1100 }, { "L7M_E1", 2800 },
		{ "L6M_E1", 2800 }, { "L2M_E1", 1100 }, { "L2B_E0", 3304 }, { "L1F_E0", 952 }, { "L9B_E0", 1200 }, { "L1D_E0", 1200 },
		{ "L3D_E0", 880 }, { "L3I_E0", 880 }, { "L18B_E0", 0 }, { "L16B_E0", 0 }, { "L4M_E1", 0 }, { "B1B_E0", 0 },
	};

	for (unsigned v = 0; v < vote_count; v++) {
		for (unsigned i = 0; i < sizeof(said) / sizeof(said[0]); i++) {
			CHECK(votes[v].address != address_of(said[i].name) + VRM_VOLTAGE || votes[v].data == said[i].most, "%s at %u mV",
			    said[i].name, votes[v].data);
		}
	}
}

/* the back camera, the front one, the ultra-wide, closed and opened: frames from each, no fault, nothing out of turn */
static void
streams(void)
{
	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	CHECK(fake_dev_open(NODE, 0) == 0, "opened");
	CHECK(command(HAKIOS_CAMERA_SENSOR, 1, ~0u) == 0, "the wide");
	CHECK(frame_of(1, 400), "the wide's frames: %s", text + (text_length > 900 ? text_length - 900 : 0));
	CHECK(told("GCC camera_ahb (0x26004): 0 -> 0x1, running") || told("camera_ahb (0x26004): 0x80000000 -> "), "camera_ahb switched on");
	CHECK(command(HAKIOS_CAMERA_SENSOR, 2, ~0u) == 0 && frame_of(2, 400), "the front one's");
	CHECK(command(HAKIOS_CAMERA_SENSOR, 3, ~0u) == 0 && frame_of(3, 400), "the ultra-wide's");
	CHECK(command(HAKIOS_CAMERA_SENSOR, 4, ~0u) == ENODEV, "pandora's tele has no table here");
	CHECK((*cell(CPAS_PHYS + CPAS_AON_CAM_SEL0) & 0x101) == 0 && (*cell(CPAS_PHYS + CPAS_AON_CAM_SEL1) & 0x101) == 0,
	    "both PHYs with an AON select on the main path: %#x %#x", *cell(CPAS_PHYS + CPAS_AON_CAM_SEL0),
	    *cell(CPAS_PHYS + CPAS_AON_CAM_SEL1));
	/* closed and opened again at once, while the sensor goes down: no fault of the camera's */
	for (unsigned i = 0; i < 8; i++) {
		CHECK(fake_dev_close(NODE) == 0 && (usleep(400 * i), fake_dev_open(NODE, 0)) == 0, "closed and opened");
		CHECK(frame_of(3, 400), "frames after it, %u", i);
	}
	CHECK(!told("ended by itself"), "no run taken for a failed one");
	fake_dev_close(NODE);
	WAIT_FOR(!dev.streams, 2000);
	CHECK(!dev.streams, "the sensor's stream off after the close");
	CHECK(slots_shared == 30 && slots_taken_back == 0, "the slots stay for the next open: %u, %u", slots_shared, slots_taken_back);
	voltages();
}

/* the node is gone, whoever still has it open is told: what iOS makes of a phone without a camera */
static void
no_camera(void)
{
	CHECK(told("NO CAMERA for the rest of the run"), "said");
	CHECK(fake_dev_open(NODE, 0) == -1, "the node taken away");
	CHECK(cam_dev_open(0, 0, 0, NULL) == EIO, "an open under way when it went");
}

static void
bus_clock_off(void)
{
	dead_branch = GCC_PHYS + GCC_CAMERA_AHB;
	start("cam=5");
	WAIT_FOR(told("NO CAMERA"), 5000);
	CHECK(told("its clock controller is not touched"), "said");
	no_camera();
}

static void
power_domain_off(void)
{
	gdsc_dead = true;
	start("cam=5");
	WAIT_FOR(told("NO CAMERA"), 5000);
	CHECK(told("the top power domain is off: the path is not touched"), "said");
	no_camera();
}

/* opened before the set-up fails: the read that waits gets its error then, not EAGAIN for ever */
static void
opened_before(void)
{
	int error = EAGAIN;

	dead_branch = CAMCC_PHYS + 0x2115c;     /* ife_lite */
	start("cam=5 cam8_lazy=1");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	usleep(50000);
	CHECK(!told("the cameras, level"), "cam8_lazy: nothing touched before the first open");
	CHECK(fake_dev_open(NODE, 0) == 0, "opened");
	for (unsigned i = 0; i < 100 && error == EAGAIN; i++) {
		error = cam_dead ? EIO : fake_dev_read(NODE, frame, sizeof(struct hakios_camera_frame));
	}
	CHECK(error == EIO, "the read: %d", error);
	WAIT_FOR(told("NO CAMERA"), 1000);
	no_camera();
}

/* the CAMNOC never accepts: its registers are not touched (the model's rule), six tries, then no camera */
static void
noc_refused(void)
{
	noc_refuses = true;
	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	for (unsigned i = 0; i < 6; i++) {
		int error = EAGAIN;

		CHECK(fake_dev_open(NODE, 0) == 0, "open %u", i);
		for (unsigned t = 0; t < 200 && error == EAGAIN; t++) {
			error = fake_dev_read(NODE, frame, sizeof(struct hakios_camera_frame));
		}
		CHECK(error == EIO, "read %u: %d", i, error);
		if (i < 5) {
			fake_dev_close(NODE);
		}
	}
	WAIT_FOR(told("NO CAMERA"), 2000);
	CHECK(camnoc_reads == 0 && times_told("ended by itself") == 6, "%u reads, %u runs", camnoc_reads, times_told("ended by itself"));
	no_camera();
	CHECK(slots_taken_back == 30, "the memory's slots given back: %u", slots_taken_back);
}

/* a branch off since the last run is switched on again; one that stays off is no run, and nothing is read */
static void
clock_lost(void)
{
	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	fake_dev_open(NODE, 0);
	CHECK(command(HAKIOS_CAMERA_SENSOR, 2, ~0u) == 0 && frame_of(2, 400), "the front one's frames");
	fake_dev_close(NODE);
	WAIT_FOR(times_told("powered down") == 1, 2000);
	usleep(20000);
	*cell(CAMCC_PHYS + 0x2119c) = 0;
	CHECK(fake_dev_open(NODE, 0) == 0 && frame_of(2, 400), "frames again");
	CHECK(told("path: ife_lite_ahb was off since the last run: on again"), "said");
	fake_dev_close(NODE);
	WAIT_FOR(times_told("powered down") == 2, 2000);
	usleep(20000);
	dead_branch = CAMCC_PHYS + 0x2119c;
	CHECK(fake_dev_open(NODE, 0) == 0 && !frame_of(2, 400), "no frames");
	CHECK(told("path: ife_lite_ahb is off: no run, the path is not touched"), "said");
}

/*
 * The power domain gone: path_off() names it, from camcc alone. (Only the look itself: a domain that goes in the 300 us
 * between two reads of a running stream takes the phone with it whatever the driver looks at once a second.)
 */
static void
power_lost(void)
{
	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	fake_dev_open(NODE, 0);
	CHECK(command(HAKIOS_CAMERA_SENSOR, 2, ~0u) == 0 && frame_of(2, 400), "the front one's frames");
	CHECK(path_off(true) == NULL, "all of it on");
	fake_dev_close(NODE);
	WAIT_FOR(told("powered down"), 2000);
	usleep(20000);
	gdsc_dead = true;
	CHECK(strcmp(path_off(true), "titan_top_gdsc") == 0 && strcmp(path_off(false), "titan_top_gdsc") == 0, "seen off");
	CHECK(fake_dev_open(NODE, 0) == 0 && !frame_of(2, 400) && told("titan_top_gdsc is off: no run"), "no run");
}

/* frames stop: a second later the run is over, EIO; the next open starts anew and streams */
static void
stalled(void)
{
	int error = 0;
	uint64_t from;

	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	fake_dev_open(NODE, 0);
	CHECK(command(HAKIOS_CAMERA_SENSOR, 2, ~0u) == 0 && frame_of(2, 400), "the front one's frames");
	frames_stop = true;
	from = mach_absolute_time();
	while ((error == 0 || error == EAGAIN) && mach_absolute_time() - from < 5 * NSEC_PER_SEC) {
		error = fake_dev_read(NODE, frame, sizeof(frame));
	}
	CHECK(error == EIO && told("no new frame for 1 s"), "the read: %d", error);
	WAIT_FOR(told("ended by itself (1 of 6)"), 2000);
	CHECK(told("ended by itself (1 of 6)") && !dev.streams, "the sensor's stream off");
	frames_stop = false;
	/* opened by a second one while the first keeps it open: another try, too */
	CHECK(fake_dev_open(NODE, 0) == 0 && frame_of(2, 400), "frames after another open");
}

static void
hold_clock_at(unsigned count)
{
	clock_held |= count == 100;
}

/*
 * a bus whose clock line stays low, a sensor that is not there, one that stops acknowledging, a clock line held from the
 * middle of the table on: each over within seconds
 */
static void
sensor_trouble(void)
{
	static const char *const said[] = { "the clock line stays low", "does not answer at", "nobody acknowledges",
		"writes: the bus's clock line stays low" };

	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	for (unsigned i = 0; i < 4; i++) {
		uint64_t from = mach_absolute_time();
		int error = EAGAIN;

		clock_held = i == 0;
		sensor_absent = i == 1;
		refuse_from = i == 2 ? 100 : 0;
		at_write = i == 3 ? hold_clock_at : NULL;
		dev.writes = 0;
		CHECK(fake_dev_open(NODE, 0) == 0, "open");
		CHECK(i != 0 || command(HAKIOS_CAMERA_SENSOR, 1, ~0u) == 0, "the wide");
		while (error == EAGAIN && mach_absolute_time() - from < 20 * NSEC_PER_SEC) {
			error = fake_dev_read(NODE, frame, sizeof(struct hakios_camera_frame));
		}
		CHECK(error == EIO && mach_absolute_time() - from < 5 * NSEC_PER_SEC, "%s: %d after %llu ms", said[i], error,
		    (unsigned long long)((mach_absolute_time() - from) / NSEC_PER_MSEC));
		CHECK(told(said[i]) || (i == 0 && told("no acknowledgement of")), "said: %s", said[i]);
		CHECK(!dev.streams, "not streaming");
		fake_dev_close(NODE);
	}
	clock_held = sensor_absent = false;
	refuse_from = 0;
	at_write = NULL;
	CHECK(fake_dev_open(NODE, 0) == 0 && frame_of(1, 400), "a sensor that is well again: frames");
}

/* closed in the middle of the table: the run ends there, and it is no failed one */
static void
close_at_write(unsigned count)
{
	if (count == 200) {
		cam_want = false;               /* (as cam_dev_close() leaves it; the model holds the bus here) */
	}
}

static void
closed_in_the_table(void)
{
	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	at_write = close_at_write;
	fake_dev_open(NODE, 0);
	WAIT_FOR(told("the camera is not wanted any more"), 10000);
	WAIT_FOR(told("powered down"), 2000);
	CHECK(told("the camera is not wanted any more") && told("powered down"), "ended in the table");
	at_write = NULL;
	CHECK(fake_dev_open(NODE, 0) == 0 && command(HAKIOS_CAMERA_SENSOR, 2, ~0u) == 0 && frame_of(2, 400), "the next open's frames");
	CHECK(!told("ended by itself"), "not a failed run");
}

/* faults of the SMMU's in the camera's window end the run after three; touch's own do not */
static void
smmu_faults_end_it(void)
{
	int error = 0;
	uint64_t from;

	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	fake_dev_open(NODE, 0);
	CHECK(command(HAKIOS_CAMERA_SENSOR, 2, ~0u) == 0 && frame_of(2, 400), "the front one's frames");
	smmu_far = 0x100040;
	smmu_fsr = 2;
	usleep(2200000);
	CHECK(frame_of(2, 50) && !told("SMMU fault 1"), "a fault of touch's is touch's");
	smmu_far = CAM_IOVA + 0x5000;
	from = mach_absolute_time();
	while ((error == 0 || error == EAGAIN) && mach_absolute_time() - from < 8 * NSEC_PER_SEC) {
		error = fake_dev_read(NODE, frame, sizeof(frame));
	}
	CHECK(error == EIO && told("SMMU fault 3"), "ended: %d", error);
}

/* cam8_allow=3: the OV50Ms alone; the wide asked for is not there, and its supplies are never touched */
static void
allowed(void)
{
	start("cam=5 cam8_allow=3");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	fake_dev_open(NODE, 0);
	CHECK(command(HAKIOS_CAMERA_SENSOR, 1, ~0u) == ENODEV, "the wide");
	CHECK(command(HAKIOS_CAMERA_SENSOR, 2, ~0u) == 0 && frame_of(2, 400), "the front one's frames");
	for (unsigned v = 0; v < vote_count; v++) {
		CHECK(votes[v].address >> 12 != address_of("L2B_E0") >> 12 && votes[v].address >> 12 != address_of("L1F_E0") >> 12,
		    "a supply of the wide's voted");
	}
}

/* cam8=5 cam8_cams=7, the package that goes step by step: three cameras, one frame each, the slots given back at the end */
static void
step_by_step(void)
{
	start("cam8=5 cam8_cams=7 cam8_step=20 cam8_diag=1");
	/* (the frame before is read by the computer before the next camera's comes) */
	for (unsigned i = 0; i < 60000 && !told("cam8: done"); i++) {
		cam_frame_state = cam_frame_state == 2 ? 3 : cam_frame_state;
		usleep(1000);
	}
	CHECK(told("cam8: done"), "to its end");
	CHECK(times_told("sensor: stream on acknowledged") == 3 && times_told("powered down") == 3, "three cameras: %u, %u",
	    times_told("sensor: stream on acknowledged"), times_told("powered down"));
	CHECK(slots_shared == 8 && slots_taken_back == 8 && !path_armed, "the slots: %u, %u", slots_shared, slots_taken_back);
	voltages();
	if (getenv("CAMERA_LOG") != NULL) {
		fprintf(stderr, "%s", text);
	}
}

/* a write master nobody could switch off keeps its mapping */
static void
mapping_kept(void)
{
	start("cam8=3");
	WAIT_FOR(told("cam8: done"), 5000);
	CHECK(told("cam8: done") && cam_memory_on(CAM_BYTES), "the memory");
	path_armed = true;
	dead_branch = CAMCC_PHYS + 0x2115c;
	path_stop();
	CHECK(told("they are not touched") && path_armed, "not stopped, and known not to be");
	cam_memory_off();
	CHECK(slots_taken_back == 0 && told("stay mapped"), "kept");
	dead_branch = 0;
	path_stop();
	cam_memory_off();
	CHECK(slots_taken_back == 1, "given back once it is stopped");
}

/* popsicle: the wide on CSIPHY 1, the tele its own; as before */
static void
popsicle(void)
{
	pandora = false;
	start("cam=5");
	WAIT_FOR(told("ios: /dev/hakios-camera made"), 5000);
	fake_dev_open(NODE, 0);
	CHECK(command(HAKIOS_CAMERA_SENSOR, 1, ~0u) == 0 && frame_of(1, 400), "the wide's frames");
	CHECK(told("CSIPHY 1 configured"), "on its PHY");
	CHECK(command(HAKIOS_CAMERA_SENSOR, 4, ~0u) == 0 && frame_of(4, 400), "the tele's");
	CHECK(!told("ended by itself"), "no failed run");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "streams", streams }, { "bus_clock_off", bus_clock_off }, { "power_domain_off", power_domain_off },
		{ "opened_before", opened_before }, { "noc_refused", noc_refused }, { "clock_lost", clock_lost }, { "power_lost", power_lost },
		{ "stalled", stalled }, { "sensor_trouble", sensor_trouble }, { "closed_in_the_table", closed_in_the_table },
		{ "smmu_faults_end_it", smmu_faults_end_it }, { "allowed", allowed }, { "step_by_step", step_by_step },
		{ "mapping_kept", mapping_kept }, { "popsicle", popsicle },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			_exit(failures ? 1 : 0);        /* (the driver's thread still runs) */
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
