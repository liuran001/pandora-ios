/*
 * pandora's rear touch from raw frames: the working out of fingers (drivers/board/rear_thp.h) given frames made here -- the crossings
 * under a finger, noise, a charger's stripes, a hand -- and the first bytes of frames the phone logged; then the driver's own loop
 * (goodix.c, rear_thp_loop()) against a model of the chip: its interrupt line, its frames, its monitoring, sleep and reset.
 * The frames made here are what the vendor's sources say a frame is; no whole one of the phone's has been seen yet.
 *
 *   touch_rear_thp_test SCENARIO
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

static struct { uint32_t type, finger, x, y; } posted[4096];
static volatile unsigned posts;
static volatile bool wanted = true;

void hakios_touch_post(uint32_t type __unused, uint32_t finger __unused, uint32_t x __unused, uint32_t y __unused) { }
bool hakios_rear_touch_wanted(void) { return wanted; }

void
hakios_rear_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	if (posts < 4096) {
		posted[posts].type = type;
		posted[posts].finger = finger;
		posted[posts].x = x;
		posted[posts].y = y;
	}
	posts++;
}

static uint32_t model_rd(vm_offset_t address);
static void model_wr(vm_offset_t address, uint32_t value);
uint32_t hakios_test_rd(vm_offset_t address) { return model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
void hakios_tl(const char *format __unused, ...) { }
void hakios_rpmh_lock(void) { }
void hakios_rpmh_unlock(void) { }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/goodix.c"
#undef printf

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- frames ------------------------------------------------------------------------------------- */

static double glass[THP_NODES];                 /* the frame being made, as crossings */
static unsigned seed = 1;

static int
dice(int most)                                  /* -most .. most */
{
	seed = seed * 1103515245u + 12345u;
	return most == 0 ? 0 : (int)((seed >> 8) % (2 * (unsigned)most + 1)) - most;
}

/* e to the -v, near enough (without the maths library) */
static double
bell(double v)
{
	double b = 1 / (1 + v / 64);

	for (int i = 0; i < 6; i++) {
		b *= b;
	}
	return b;
}

/* a finger at a place as seen (904 x 572, the cameras at the left), HEIGHT at its middle, WIDTH in crossings */
static void
finger(double x, double y, double height, double width)
{
	double c0 = (x - 32) / (839.0 / 13), r0 = (571 - y - 32) / (508.0 / 8);

	for (int r = 0; r < THP_ROWS; r++) {
		for (int c = 0; c < THP_COLS; c++) {
			glass[r * THP_COLS + c] += height * bell(((r - r0) * (r - r0) + (c - c0) * (c - c0)) / (2 * width * width));
		}
	}
}

static void
noise(int most)
{
	for (int i = 0; i < THP_NODES; i++) {
		glass[i] += dice(most);
	}
}

static void
put16(uint8_t *p, int v)
{
	p[0] = (uint8_t)((unsigned)v >> 8);
	p[1] = (uint8_t)v;
}

static void
put32(uint8_t *p, uint32_t v)
{
	put16(p, (int)(v >> 16));
	put16(p + 2, (int)(v & 0xffff));
}

#define FRAME_LENGTH    2456

/* the glass as a frame of the chip's, whole; the glass is empty after it */
static void
frame_make(uint8_t *f, uint16_t count, uint32_t flags)
{
	memset(f, 0, FRAME_LENGTH);
	f[0] = 0xa5;
	f[1] = 0x62;
	put16(f + 2, count);
	f[0x30] = THP_COLS;
	f[0x31] = THP_ROWS;
	put16(f + 0x2c, FRAME_LENGTH);
	for (int r = 0; r < THP_ROWS; r++) {
		for (int c = 0; c < THP_COLS; c++) {
			double v = glass[r * THP_COLS + c];

			put16(f + THP_MATRIX + 2 * (flags & THP_TRANSPOSED ? c * THP_ROWS + r : r * THP_COLS + c),
			    v > 32767 ? 32767 : v < -32768 ? -32768 : (int)(v < 0 ? v - 0.5 : v + 0.5));
		}
	}
	put32(f + 8, (FRAME_LENGTH - 20) / 4);
	put32(f + 4, thp_checksum(f + 20, FRAME_LENGTH - 20));
	put32(f + 12, ~thp_be32(f + 4));
	put32(f + 16, ~thp_be32(f + 8));
	memset(glass, 0, sizeof(glass));
}

/* ---- the working out by itself -------------------------------------------------------------------- */

static struct thp thp;
static uint32_t clock_ms = 1000, make_flags;
static struct { struct thp_event e; uint32_t ms; } told[8192];
static unsigned tells;

static unsigned
step(void)
{
	static uint8_t f[FRAME_LENGTH];
	struct thp_event e[THP_EVENTS_MOST];
	unsigned n;

	frame_make(f, (uint16_t)(clock_ms / 8), make_flags);
	n = thp_frame(&thp, f, clock_ms, e);
	for (unsigned i = 0; i < n && tells < 8192; i++) {
		told[tells].e = e[i];
		told[tells++].ms = clock_ms;
	}
	clock_ms += 8;
	return n;
}

static void
idle(unsigned frames, int level)
{
	while (frames-- > 0) {
		noise(level);
		step();
	}
}

static unsigned
count(unsigned kind)
{
	unsigned n = 0;

	for (unsigned i = 0; i < tells; i++) {
		n += told[i].e.kind == kind;
	}
	return n;
}

static void
begin(uint32_t flags)
{
	thp_start(&thp, flags);
	tells = 0;
	idle(THP_SKIP + 5, 8);
	CHECK(tells == 0, "nothing told while learning (%u)", tells);
}

static bool
near(const struct thp_event *e, int x, int y, int most)
{
	return abs(e->x - x) <= most && abs(e->y - y) <= most;
}

/* the frames' heads as the phone logged them: the counter, the checksum, its length, their complements */
static void
logged_heads(void)
{
	static const uint8_t head[20] = { 0xa5, 0x62, 0x00, 0x07, 0x00, 0x00, 0xa6, 0xe4, 0x00, 0x00, 0x02, 0x61, 0xff, 0xff, 0x59, 0x1b,
	    0xff, 0xff, 0xfd, 0x9e };
	uint8_t bad[20], f[FRAME_LENGTH];

	CHECK(thp_header_ok(head), "the phone's own frame is one");
	CHECK(thp_be32(head + 8) * 4 + 20 == FRAME_LENGTH, "of %u bytes", thp_be32(head + 8) * 4 + 20);
	for (unsigned i = 0; i < 20; i++) {
		if (i == 2 || i == 3) {
			continue;               /* (the counter has no complement) */
		}
		memcpy(bad, head, 20);
		bad[i] ^= 0x10;
		CHECK(!thp_header_ok(bad), "byte %u wrong: refused", i);
	}
	/* the checksum of an all but empty frame is of the logged ones' family: high half 0 or ffff, and even */
	for (int i = 0; i < 200; i++) {
		noise(12);
		frame_make(f, (uint16_t)i, 0);
		uint32_t sum = thp_be32(f + 4);
		CHECK((sum & 1) == 0 && (sum >> 16 == 0 || sum >> 16 == 0xffff), "checksum %#x", sum);
	}
}

static void
no_ghosts(void)
{
	static const int levels[] = { 0, 5, 15, 30, 60, 100, 200, 400, 1000 };

	for (unsigned l = 0; l < sizeof(levels) / sizeof(levels[0]); l++) {
		thp_start(&thp, 0);
		tells = 0;
		idle(20000, levels[l]);
		CHECK(tells == 0, "noise of +-%d: %u events in 20000 frames", levels[l], tells);
	}
	/* a chip that sends raw counts after all, not differences: the glass is learnt */
	int raw[THP_NODES];

	for (int i = 0; i < THP_NODES; i++) {
		raw[i] = 6000 + dice(1500);
	}
	thp_start(&thp, 0);
	tells = 0;
	for (int i = 0; i < 5000; i++) {
		for (int n = 0; n < THP_NODES; n++) {
			glass[n] = raw[n] + i * 0.05;   /* (and warms) */
		}
		noise(15);
		step();
	}
	CHECK(tells == 0, "raw counts: %u events", tells);
}

/* a charger: whole lines up or down at once, other lines and another height in each frame */
static void
charger(void)
{
	begin(0);
	for (int i = 0; i < 20000; i++) {
		for (int r = 0; r < THP_ROWS; r++) {
			int v = dice(500);

			for (int c = 0; c < THP_COLS; c++) {
				glass[r * THP_COLS + c] += v;
			}
		}
		noise(15);
		step();
	}
	CHECK(count(THP_DOWN) == 0, "rows: %u downs, %u palms", count(THP_DOWN), thp.palms);
	begin(0);
	for (int i = 0; i < 20000; i++) {
		int c = (int)((unsigned)dice(1000000) % THP_COLS), v = dice(900);

		for (int r = 0; r < THP_ROWS; r++) {
			glass[r * THP_COLS + c] += v;
		}
		noise(15);
		step();
	}
	CHECK(count(THP_DOWN) == 0, "one column: %u downs", count(THP_DOWN));
	/* a tap under it, still one tap */
	begin(0);
	for (int i = 0; i < 40; i++) {
		int v = dice(150);

		for (int n = 0; n < THP_NODES; n++) {
			glass[n] += v;
		}
		if (i >= 10 && i < 25) {
			finger(452, 286, 900, 0.8);
		}
		noise(20);
		step();
	}
	CHECK(count(THP_DOWN) == 1 && count(THP_UP) == 1 && near(&told[0].e, 452, 286, 20), "a tap: %u downs %u ups at %u, %u",
	    count(THP_DOWN), count(THP_UP), told[0].e.x, told[0].e.y);
}

/* one frame of nonsense at a crossing, however high */
static void
spike(void)
{
	begin(0);
	for (int i = 0; i < 3000; i++) {
		if (i % 7 == 0) {
			glass[(unsigned)dice(1000000) % THP_NODES] += 4000;
		}
		noise(10);
		step();
	}
	CHECK(tells == 0, "%u events", tells);
}

static void
tap_at(double x, double y, int most)
{
	begin(thp.flags);
	for (int i = 0; i < 12; i++) {
		finger(x, y, i == 0 || i == 11 ? 400 : 900, 0.8);
		noise(12);
		step();
	}
	idle(20, 12);
	CHECK(tells == 2 && told[0].e.kind == THP_DOWN && told[1].e.kind == THP_UP, "a tap at %.0f, %.0f: %u events", x, y, tells);
	CHECK(near(&told[0].e, (int)x, (int)y, most), "a tap at %.0f, %.0f: told at %u, %u", x, y, told[0].e.x, told[0].e.y);
	CHECK(told[1].ms - told[0].ms <= 12 * 8 + 8, "lifted %u ms after", told[1].ms - told[0].ms);
}

static void
taps(void)
{
	thp.flags = 0;
	for (int y = 40; y <= 532; y += 41) {
		for (int x = 40; x <= 864; x += 37) {
			tap_at(x, y, x < 110 || x > 794 || y < 110 || y > 462 ? 40 : 14);
		}
	}
	/* the very corners: told within a fingertip of them, on the panel */
	tap_at(6, 6, 50);
	tap_at(898, 6, 50);
	tap_at(6, 566, 50);
	tap_at(898, 566, 50);
}

/* the matrix's own corners: where the first and the last crossing are as seen, and what the flags do to it */
static void
directions(void)
{
	static const struct { uint32_t flags; int x, y; } first[] = { { 0, 0, 571 }, { THP_FLIP_X, 903, 571 }, { THP_FLIP_Y, 0, 0 },
	    { THP_FLIP_X | THP_FLIP_Y, 903, 0 } };

	for (unsigned i = 0; i < 4; i++) {
		begin(first[i].flags);
		for (int n = 0; n < 5; n++) {
			glass[0] = 900;
			step();
		}
		CHECK(tells == 1 && near(&told[0].e, first[i].x, first[i].y, 40), "flags %u: the first crossing at %u, %u", first[i].flags,
		    told[0].e.x, told[0].e.y);
	}
	make_flags = THP_TRANSPOSED;
	thp.flags = THP_TRANSPOSED;
	tap_at(700, 150, 20);
	make_flags = 0;
}

/* a finger across the panel, 40 to 860 in 400 ms: no lift on the way, never far behind, never back */
static void
slide(void)
{
	int last = 0, frames = 50;

	begin(0);
	for (int i = 0; i <= frames; i++) {
		finger(40 + 820.0 * i / frames, 300, 800, 0.8);
		noise(12);
		if (step() > 0) {
			int x = told[tells - 1].e.x;

			CHECK(x >= last, "frame %d: back from %d to %d", i, last, x);
			CHECK(i < 3 || abs(x - (int)(40 + 820.0 * i / frames)) < 40, "frame %d: %d behind", i, (int)(40 + 820.0 * i / frames) - x);
			CHECK(abs(told[tells - 1].e.y - 300) < 16, "off its line: %u", told[tells - 1].e.y);
			last = x;
		}
	}
	idle(10, 12);
	CHECK(count(THP_DOWN) == 1 && count(THP_UP) == 1 && count(THP_MOVE) > 30, "%u downs, %u ups, %u moves", count(THP_DOWN),
	    count(THP_UP), count(THP_MOVE));
	CHECK(told[tells - 1].e.x > 800, "lifted at %u", told[tells - 1].e.x);
}

/* a finger lying still, with noise: no move told */
static void
rest(void)
{
	begin(0);
	for (int i = 0; i < 1000; i++) {
		finger(500 + dice(3), 200 + dice(3), 800 + dice(60), 0.8);
		noise(20);
		step();
	}
	CHECK(tells == 1, "%u events", tells);
	idle(5, 20);
	CHECK(tells == 2, "%u events", tells);
}

static void
two_fingers(void)
{
	/* apart and together again, as a pinch */
	begin(0);
	for (int i = 0; i < 100; i++) {
		double half = 120 + 2.5 * (i < 50 ? i : 100 - i);

		finger(452 - half, 200, 800, 0.8);
		finger(452 + half, 380, 700, 0.8);
		noise(12);
		step();
	}
	idle(5, 12);
	CHECK(count(THP_DOWN) == 2 && count(THP_UP) == 2, "%u downs %u ups", count(THP_DOWN), count(THP_UP));
	for (unsigned i = 0; i < tells; i++) {
		bool left = told[i].e.finger == told[0].e.finger ? told[0].e.x < 452 : told[0].e.x >= 452;

		CHECK((told[i].e.x < 452) == left, "event %u: the fingers exchanged", i);
	}
	/* side by side, 150 pixels between them (two fingers of one hand) */
	begin(0);
	for (int i = 0; i < 20; i++) {
		finger(400, 286, 800, 0.8);
		finger(550, 286, 800, 0.8);
		noise(12);
		step();
	}
	CHECK(count(THP_DOWN) == 2, "side by side: %u downs", count(THP_DOWN));
	/* one lifted, the other stays itself */
	unsigned was = tells;
	for (int i = 0; i < 10; i++) {
		finger(550, 286, 800, 0.8);
		noise(12);
		step();
	}
	CHECK(tells == was + 1 && told[was].e.kind == THP_UP && told[was].e.x < 475, "one lifted: %u events, at %u", tells - was, told[was].e.x);
}

/* one big thumb, flat: one finger */
static void
thumb(void)
{
	begin(0);
	for (int i = 0; i < 20; i++) {
		finger(450, 286, 1500, 1.3);
		noise(12);
		step();
	}
	idle(5, 12);
	CHECK(count(THP_DOWN) == 1 && count(THP_UP) == 1, "%u downs", count(THP_DOWN));
}

static void
hand(void)
{
	/* laid on: nothing */
	begin(0);
	for (int i = 0; i < 200; i++) {
		finger(450, 286, 1500, 1 + (i < 100 ? i : 200 - i) * 0.05);
		finger(650, 400, 1200, 1 + (i < 100 ? i : 200 - i) * 0.05);
		noise(12);
		step();
	}
	idle(100, 12);
	CHECK(count(THP_DOWN) == count(THP_UP) && count(THP_DOWN) <= 2, "%u downs, %u ups", count(THP_DOWN), count(THP_UP));
	for (unsigned i = 0; i < tells; i++) {
		if (told[i].e.kind == THP_UP) {
			CHECK(told[i].ms - told[0].ms >= THP_PALM_MS, "lifted after %u ms: could be a tap", told[i].ms - told[0].ms);
		}
	}
	CHECK(thp.palms > 0, "taken for a hand");
	/* at once, the whole panel: nothing at all, and a tap after it works */
	begin(0);
	for (int i = 0; i < 100; i++) {
		for (int n = 0; n < THP_NODES; n++) {
			glass[n] = 900 + dice(200);
		}
		step();
	}
	idle(150, 12);
	CHECK(tells == 0, "%u events", tells);
	for (int i = 0; i < 10; i++) {
		finger(300, 300, 800, 0.8);
		step();
	}
	CHECK(count(THP_DOWN) == 1, "a tap after the hand: %u", count(THP_DOWN));
	/* a table under it for a minute, then taken up */
	begin(0);
	for (int i = 0; i < 7500; i++) {
		for (int n = 0; n < THP_NODES; n++) {
			glass[n] = 400;
		}
		noise(12);
		step();
	}
	idle(300, 12);
	CHECK(tells == 0, "a table: %u events", tells);
	for (int i = 0; i < 10; i++) {
		finger(300, 300, 800, 0.8);
		step();
	}
	CHECK(count(THP_DOWN) == 1, "a tap after the table: %u", count(THP_DOWN));
}

/* started with a finger on; the finger gone leaves a hole, which is learnt; a drop of water that stays is learnt too */
static void
learnt_again(void)
{
	thp_start(&thp, 0);
	tells = 0;
	for (int i = 0; i < 100; i++) {
		finger(450, 286, 900, 0.8);
		noise(12);
		step();
	}
	idle(200, 12);
	CHECK(tells == 0 && thp.relearnt == 1, "%u events, learnt %u", tells, thp.relearnt);
	for (int i = 0; i < 10; i++) {
		finger(450, 286, 900, 0.8);
		step();
	}
	CHECK(count(THP_DOWN) == 1, "the finger there again: %u", count(THP_DOWN));
	begin(0);
	for (int i = 0; i < 4000; i++) {
		finger(700, 100, 600, 0.7);
		noise(12);
		step();
	}
	CHECK(count(THP_DOWN) == 1 && count(THP_UP) == 1 && thp.relearnt == 1, "water: %u downs %u ups", count(THP_DOWN), count(THP_UP));
	/* the glass going slowly up, 300 in a minute: followed */
	begin(0);
	for (int i = 0; i < 7500; i++) {
		glass[60] = i * 0.08;
		noise(8);
		step();
	}
	CHECK(tells == 0, "warming: %u events", tells);
}

/* any bytes at all: no fault (the sanitizers), and every down has its lift */
static void
nonsense(void)
{
	static uint8_t f[THP_READ];
	struct thp_event e[THP_EVENTS_MOST];
	int down[THP_FINGERS] = { 0 };

	thp_start(&thp, 0);
	for (int i = 0; i < 100000; i++) {
		int level = i / 1000 % 5;

		for (unsigned b = 0; b < sizeof(f); b += 2) {
			put16(f + b, level == 0 ? dice(32767) : level == 1 ? (dice(20) > 17 ? 32767 : -32768) : dice(20) > 19 - level ? 900 : dice(10));
		}
		unsigned n = thp_frame(&thp, f, (uint32_t)i * 8 + 0xffff0000u, e);

		CHECK(n <= THP_EVENTS_MOST, "%u events", n);
		for (unsigned k = 0; k < n; k++) {
			CHECK(e[k].finger < THP_FINGERS && e[k].x < THP_WIDTH && e[k].y < THP_HEIGHT, "finger %u at %u, %u", e[k].finger, e[k].x, e[k].y);
			CHECK(down[e[k].finger] == (e[k].kind != THP_DOWN), "finger %u: kind %u out of turn", e[k].finger, e[k].kind);
			down[e[k].finger] = e[k].kind != THP_UP;
		}
	}
}

/* ---- the driver's loop, and the chip ----------------------------------------------------------------- */

static struct {
	int power;                      /* register 0xa5 */
	int output;                     /* register 0x9e */
	bool chatty, dead, held;        /* frames without a finger while it monitors; does not answer; in reset */
	double x, y;                    /* a finger, x < 0: none */
	uint64_t next;
	uint16_t count;
	bool waits;                     /* a frame waits: the line is low */
	unsigned reads, bytes, looks, sleeps, monitors, resets, host_resets;
} chip = { .output = 0x41, .x = -1 };

static vm_offset_t int_io, reset_io;
static uint8_t chip_frame[THP_FRAME_MOST];

static void
chip_runs(void)
{
	uint64_t now = micros_now();

	if (chip.dead || chip.held || chip.power == 3 || now < chip.next || (chip.power == 1 && chip.x < 0 && !chip.chatty)) {
		return;
	}
	chip.next = now + 8333;
	if (chip.x >= 0) {
		finger(chip.x, chip.y, 900, 0.8);
	}
	noise(12);
	frame_make(chip_frame, ++chip.count, 0);
	chip.waits = true;
}

static uint32_t
model_rd(vm_offset_t address)
{
	if (address == int_io && int_io != 0) {
		chip.looks++;
		chip_runs();
		return chip.waits ? 0 : 1;
	}
	return 0;
}

static void
model_wr(vm_offset_t address, uint32_t value)
{
	if (address == reset_io && reset_io != 0) {
		bool high = value >> 1 & 1;

		if (high && chip.held) {
			chip.power = 0;
			chip.output = 0x41;
			chip.resets++;
			chip.waits = false;
		}
		chip.held = !high;
	}
}

static bool
chip_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	uint32_t n = (uint32_t)tx[2] << 8 | tx[3];

	memset(rx, 0, length);
	if (chip.dead || chip.held) {
		rx[3] = 0x80;
		return true;
	}
	if (tx[1] == FOCALTECH_READ_CTRL) {
		static uint8_t data[THP_FRAME_MOST];

		memset(data, 0, sizeof(data));
		if (tx[0] == FOCALTECH_CHIP_ID_H) {
			data[0] = 0x55;
		} else if (tx[0] == FOCALTECH_CHIP_ID_L) {
			data[0] = 0x72;
		} else if (tx[0] == 0x9e) {
			data[0] = (uint8_t)chip.output;
		} else if (tx[0] == FOCALTECH_TOUCH_DATA) {
			memcpy(data, chip_frame, n);
			chip.waits = false;
			chip.reads++;
			chip.bytes += n;
		}
		uint16_t crc = focaltech_crc(data, n);

		memcpy(rx + 7, data, n);
		rx[7 + n] = (uint8_t)crc;
		rx[8 + n] = (uint8_t)(crc >> 8);
		return true;
	}
	if (tx[0] == 0xa5) {
		chip.power = tx[7];
		chip.sleeps += tx[7] == 3;
		chip.monitors += tx[7] == 1;
		chip.waits = false;
	} else if (tx[0] == 0x9e) {
		chip.output = tx[7];
	} else if (tx[0] == 0xb6) {
		chip.host_resets++;
	} else {
		CHECK(tx[0] == 0x35 || tx[0] == 0x8b, "register %#x written", tx[0]);
	}
	return true;
}

static void *
loop_thread(void *unused __unused)
{
	rear_thp_loop();
	return NULL;
}

static pthread_t thread;

static void
loop_starts(void)
{
	board = "pandora";
	goodix_wired = &pandora_rear;
	rear_mode = rear_focaltech = true;
	touch_chip = TOUCH_FOCALTECH;
	focaltech_id_h = 0x55;
	focaltech_id_l = 0x72;
	tlmm = 0x100000;
	int_io = (vm_offset_t)GPIO_IO(PIN_INT);
	reset_io = (vm_offset_t)GPIO_IO(PIN_RESET);
	spi_transfer = chip_transfer;
	pthread_create(&thread, NULL, loop_thread, NULL);
}

static void
loop_ends(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	pthread_join(thread, NULL);
}

static void
touch_for(double x, double y, unsigned ms)
{
	chip.y = y;
	chip.x = x;
	usleep(ms * 1000);
	chip.x = -1;
	usleep(100 * 1000);
}

/* a tap at once and one after the chip was left to monitor by itself: the reads stop while nobody touches */
static void
loop_taps(void)
{
	loop_starts();
	usleep(300 * 1000);
	touch_for(700, 150, 120);
	CHECK(posts == 2 && posted[0].type == HAKIOS_TOUCH_DOWN && posted[1].type == HAKIOS_TOUCH_UP, "%u events", posts);
	CHECK(abs((int)(posted[0].x * 903 / 65535) - 700) < 20 && abs((int)(posted[0].y * 571 / 65535) - 150) < 20, "at %u, %u",
	    posted[0].x * 903 / 65535, posted[0].y * 571 / 65535);
	usleep(1200 * 1000);
	CHECK(chip.monitors == 1 && chip.power == 1, "left to monitor: %u", chip.monitors);
	unsigned reads = chip.reads, looks = chip.looks;
	usleep(1000 * 1000);
	CHECK(chip.reads == reads, "read %u times with nobody touching", chip.reads - reads);
	CHECK(chip.looks - looks < 60, "looked %u times in a second", chip.looks - looks);
	touch_for(200, 400, 120);
	usleep(100 * 1000);             /* (this chip says nothing of the lift while it monitors: missed after 100 ms) */
	CHECK(posts == 4, "%u events", posts);
	loop_ends();
	CHECK(chip.resets == 0 && thp_seen.bad == 0, "%u resets, %u bad", chip.resets, thp_seen.bad);
}

/* a chip that goes on sending while it monitors: looked at seldom, a touch still seen */
static void
loop_chatty(void)
{
	chip.chatty = true;
	loop_starts();
	usleep(2800 * 1000);
	CHECK(logged("goes on sending frames"), "said: %s", log_text);
	unsigned reads = chip.reads;
	usleep(1000 * 1000);
	CHECK(chip.reads - reads <= 20, "%u reads a second", chip.reads - reads);
	touch_for(200, 400, 250);
	CHECK(posts == 2, "%u events", posts);
	loop_ends();
}

/* the screen off with a finger on: lifted, the chip asleep and never read; on again: reset, and a tap works */
static void
loop_screen_off(void)
{
	loop_starts();
	usleep(300 * 1000);
	chip.y = 300;
	chip.x = 450;
	usleep(150 * 1000);
	wanted = false;
	usleep(100 * 1000);
	CHECK(posts == 2 && posted[1].type == HAKIOS_TOUCH_UP, "lifted: %u events", posts);
	CHECK(chip.sleeps == 1 && chip.power == 3, "asleep");
	chip.x = -1;
	unsigned reads = chip.reads;
	usleep(600 * 1000);
	CHECK(chip.reads == reads, "%u reads asleep", chip.reads - reads);
	wanted = true;
	usleep(700 * 1000);
	CHECK(chip.resets == 1 && chip.host_resets == 1, "reset %u", chip.resets);
	touch_for(450, 300, 120);
	CHECK(posts == 4, "%u events", posts);
	loop_ends();
}

/* the recorder: a touch's frames in the log, whole numbers in lines the log takes; then the chip's own coordinates asked for */
static void
loop_recorder(void)
{
	rear_touch_rec = 2;
	loop_starts();
	usleep(400 * 1000);
	CHECK(logged("RIGHT; its own length 2456"), "the whole frame's checksum: %s", log_text);
	touch_for(700, 150, 120);
	usleep(200 * 1000);
	CHECK(logged("rt: touch 1: ") && logged("rt: node 1.0 +0 ") && logged("rt: node 1.2 +84 ") && logged("rt: self 1.0 +42 "), "%s", log_text);
	for (const char *l = log_text; *l; ) {
		const char *end = strchr(l, '\n');
		size_t length = end ? (size_t)(end - l) : strlen(l);

		CHECK(length < 400, "a line of %zu", length);
		l += length + (end != NULL);
	}
	for (int i = 0; i < 4; i++) {
		touch_for(100 + 200 * i, 300, 100);
		usleep(200 * 1000);
	}
	usleep(200 * 1000);
	CHECK(chip.output == 0 && logged("THE SAME TOUCHES AGAIN"), "asked for coordinates");
	loop_ends();
	CHECK(posts == 10, "%u events", posts);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "logged_heads", logged_heads }, { "no_ghosts", no_ghosts }, { "charger", charger }, { "spike", spike }, { "taps", taps },
		{ "directions", directions }, { "slide", slide }, { "rest", rest }, { "two_fingers", two_fingers }, { "thumb", thumb },
		{ "hand", hand }, { "learnt_again", learnt_again }, { "nonsense", nonsense }, { "loop_taps", loop_taps },
		{ "loop_chatty", loop_chatty }, { "loop_screen_off", loop_screen_off }, { "loop_recorder", loop_recorder },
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
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
