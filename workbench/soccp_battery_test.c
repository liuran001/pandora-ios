/*
 * An SM8850's battery from the charger's processor (drivers/board/soccp_battery.c), run as a host program against a model of
 * that processor: the shared memory as the boot loader lays it out, GLINK's two queues in it, and a thread that is the SoCCP -- it
 * says its version, opens its channels, offers buffers and answers the battery manager's questions, or does it wrongly when a
 * scenario says so. What is checked: what iOS's power source is handed, and that nothing but questions is ever sent.
 *
 *   soccp_battery_test SCENARIO      one scenario a process: the driver keeps its state in statics
 *
 * charge_control_test.c includes this file (CHARGE_CONTROL_TEST) for the model, and has its own scenarios.
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define AREA            0x200000u
#define PARTITION       0x10000u
#define PARTITION_SIZE  0x10000u
#define OURS_SIZE       2048u                   /* small: the queues go round many times */
#define THEIRS_SIZE     1024u

static _Alignas(4096) uint8_t area[AREA];
static _Alignas(64) volatile uint32_t doorbells[0x1000 / 4];
static unsigned mapped_elsewhere;

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size)
{
	if (phys == 0x81d00000 && size <= AREA) {
		return (vm_offset_t)area;
	}
	if (phys == 0x0f100000) {
		return phys;            /* the pins' model */
	}
	if (phys == 0x01106000 && size <= sizeof(doorbells)) {
		return (vm_offset_t)doorbells;
	}
	mapped_elsewhere++;
	return 0;
}

/* the fuel gauge, on two of the pins' model (i2c_device_model.h); everything else is memory */
#define I2C_DEVICE_SDA 52
#define I2C_DEVICE_SCL 53
#define I2C_DEVICE_ADDRESS 0x55
#include "i2c_device_model.h"

#ifdef CHARGE_CONTROL_TEST
static void the_power(void);                    /* the charger, the pump and the battery: worked out before the driver looks at one */
#endif

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (a >= 0x0f100000 && a < 0x0f200000) {
		i2c_device_looked_at(a);
		return tlmm_model_rd(a);
	}
	return *(volatile uint32_t *)a;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	if (a >= 0x0f100000 && a < 0x0f200000) {
		tlmm_model_wr(a, v);
#ifdef CHARGE_CONTROL_TEST
		the_power();
#endif
	} else {
		*(volatile uint32_t *)a = v;
	}
}

#pragma GCC diagnostic ignored "-Wformat"
#define HAKIOS_MMIO_TEST 1
#define KERNEL 1
#define scnprintf snprintf
#include <sys/board/input.h>
static volatile int pack_told;                   /* what board/thermal.c is told of the pack, tenths of a degree */
void hakios_thermal_battery(int32_t tenths);
void
hakios_thermal_battery(int32_t tenths)
{
	pack_told = tenths;
}
static volatile bool sampling;                   /* board/idle_probe.c measures a stretch */
static volatile unsigned samples;
static volatile int sampled[4];
bool hakios_idle_probe_sampling(void);
bool hakios_idle_probe_sampling(void) { return sampling; }
void hakios_idle_probe_sample(int32_t in_mv, int32_t in_ma, int32_t mv, int32_t ma);
void
hakios_idle_probe_sample(int32_t in_mv, int32_t in_ma, int32_t mv, int32_t ma)
{
	sampled[0] = in_mv; sampled[1] = in_ma; sampled[2] = mv; sampled[3] = ma;
	__sync_synchronize();
	samples++;
}
static volatile int going_down;                  /* bsd/kern/kern_shutdown.c's: the phone is on its way out */
int get_system_inshutdown(void);
int get_system_inshutdown(void) { return going_down; }
#ifdef CHARGE_CONTROL_TEST
static void waits(uint32_t interval, uint32_t scale);   /* the driver's time is the test's own */
#define delay_for_interval(interval, scale) waits(interval, scale)
#include "charge_record_file.h"
#endif
#include "board/board.c"
#include "board/soccp_battery.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the SoCCP ------------------------------------------------------------------------------------------------ */

static int temperature_at = 12;                 /* the temperature's number in its list: 12, or 13 on other firmware */
static int refuses = -1;                        /* a property it answers with an error */
static bool silent_soccp, opens_nothing, no_partition, nonsense, closes_after_a_while;
static bool xiaomi;                             /* it has Xiaomi's charge manager, and none of Qualcomm's list */
static volatile uint32_t bus_uv = 5012000;
static bool spoken_to, spoken_to_and_read;      /* by the boot loader: its version said and answered; the answers read, too */
static int capacity = 5630, current_ua = -412000;
static volatile unsigned questions, not_questions, wrong;
static uint32_t descriptor_at, ours_at, theirs_at;
static volatile unsigned reports;
static struct hakios_battery_state last;

void
hakios_battery_report(const struct hakios_battery_state *b)
{
	last = *b;
	__sync_synchronize();
	reports++;
}

/* a question to Xiaomi's manager, answered by the test (its data after out[7]); false: as below */
static bool (*manager)(uint32_t opcode, uint32_t property, const uint8_t *data, uint32_t *result, uint8_t *answer);

static uint32_t their_mark(uint32_t which) { return *(volatile uint32_t *)(area + descriptor_at + which); }
static void their_set(uint32_t which, uint32_t v) { __sync_synchronize(); *(volatile uint32_t *)(area + descriptor_at + which) = v; __sync_synchronize(); }

static void
says(uint16_t command, uint16_t p1, uint32_t p2, const void *more, uint32_t length)
{
	struct glink_message m = { command, p1, p2 };
	uint32_t head = their_mark(GLINK_THEIR_HEAD), padded = (uint32_t)(sizeof(m) + length + 7) & ~7u;

	while (glink_queue_room(head, their_mark(GLINK_THEIR_TAIL), THEIRS_SIZE) < padded) {
		usleep(100);
	}
	glink_queue_put(area + theirs_at, THEIRS_SIZE, head, &m, sizeof(m), more, length);
	their_set(GLINK_THEIR_HEAD, glink_queue_after(head, padded, THEIRS_SIZE));
}

/* a message on the battery manager's channel, in one piece or two */
static void
sends(const void *data, uint32_t length, uint32_t first, uint32_t buffer)
{
	uint8_t piece[300];
	uint32_t sizes[2] = { first, length - first };

	memcpy(piece, sizes, 8);
	memcpy(piece + 8, data, first);
	says(GLINK_DATA, 7, buffer, piece, 8 + first);
	if (first < length) {
		sizes[0] = length - first;
		sizes[1] = 0;
		memcpy(piece, sizes, 8);
		memcpy(piece + 8, (const uint8_t *)data + first, length - first);
		says(GLINK_DATA_MORE, 7, buffer, piece, 8 + length - first);
	}
}

static uint32_t
value_of(uint32_t opcode, uint32_t property)
{
	if (opcode == 0x32) {
		return (const uint32_t[12]){ 1, 5012000, 9000000, 1480000, 3000000, 1500000, 4, 1 }[property % 12];
	}
	if (temperature_at == 13 && property >= 12) {
		return property == 12 ? 0 : (const uint32_t[12]){ 3120, 2, 3500000, 41, 6300000, 6100000 }[(property - 13) % 12];
	}
	switch (property) {
	case 0: return 2;
	case 2: return 1;
	case 4: return (uint32_t)capacity;
	case 7: return nonsense ? 12 : 3871000;
	case 9: return (uint32_t)current_ua;
	case 12: return 3120;
	case 13: return 2;
	case 14: return 3500000;
	case 15: return 41;
	case 16: return 6300000;
	case 17: return 6100000;
	default: return property;
	}
}

static void *
the_soccp(__unused void *argument)
{
	uint32_t offered[OUR_INTENTS] = { 0 }, next = 0;
	unsigned answered = 0;

	for (;;) {
		uint32_t tail = their_mark(GLINK_OUR_TAIL), unread = glink_queue_unread(their_mark(GLINK_OUR_HEAD), tail, OURS_SIZE);
		struct glink_message m;
		uint8_t body[512] = { 0 };
		uint32_t length, piece = 0;

		if (unread < sizeof(m)) {
			usleep(50);
			continue;
		}
		glink_queue_peek(area + ours_at, OURS_SIZE, tail, 0, &m, sizeof(m));
		glink_queue_peek(area + ours_at, OURS_SIZE, tail, 8, body, MIN(unread - 8, sizeof(body)));
		memcpy(&piece, body, 4);
		length = (uint32_t)glink_message_length(&m, piece);
		if (length > unread) {
			wrong++;                /* (the driver moves its head over whole messages only) */
			return NULL;
		}
		their_set(GLINK_OUR_TAIL, glink_queue_after(tail, length, OURS_SIZE));
		if (silent_soccp) {
			continue;
		}
		if (m.command == GLINK_VERSION || (spoken_to && m.command == GLINK_VERSION_ACK)) {
			if (m.command == GLINK_VERSION) {
				says(GLINK_VERSION_ACK, 1, m.param2 & 1, NULL, 0);
				says(GLINK_VERSION, 1, 1, NULL, 0);
			}
			if (!opens_nothing) {
				says(GLINK_OPEN, 3, 6, "other\0\0", 8);
				says(GLINK_OPEN, 7, 20, "PMIC_RTR_SOCCP_APPS\0\0\0\0", 24);
			}
		} else if (m.command == GLINK_OPEN) {
			says(GLINK_OPEN_ACK, m.param1, 0, NULL, 0);
			says(GLINK_INTENT, 7, 2, (const uint32_t[4]){ 64, 100, 512, 101 }, 16);
		} else if (m.command == GLINK_INTENT) {
			uint32_t w[2];

			memcpy(w, body, 8);
			offered[(w[1] - 1) % OUR_INTENTS] = w[0];
		} else if (m.command == GLINK_DATA) {
			struct battmgr_message q;
			uint32_t to = next++ % OUR_INTENTS;

			memcpy(&q, body + 8, sizeof(q));
			if (manager != NULL && q.owner == 32778 && q.type == 1 && piece == 276 && m.param1 == OUR_CHANNEL && m.param2 == 101) {
				uint32_t out[70] = { 32778, 1, q.opcode, q.words[0], 0, q.words[1], 0 };

				says(GLINK_DONE_REUSE, 7, m.param2, NULL, 0);
				if (manager(q.opcode, q.words[0], body + 8 + 20, &out[4], (uint8_t *)&out[6])) {
					sends(out, sizeof(out), 200, to + 1);
				}
				continue;
			}
			if (q.owner == 32778 && q.type == 1 && q.opcode == 1 && piece == 276 && m.param1 == OUR_CHANNEL && m.param2 == 101) {
				/* Xiaomi's: property, number, room -> property, result, number, data */
				uint32_t out[70] = { 32778, 1, 1, q.words[0], !xiaomi, q.words[1], 0 };

				out[6] = q.words[0] == 0x20002 ? bus_uv : q.words[0] == 0x2001 ? 1 : q.words[0] == 0x20004 ? 480000 : 7;
				says(GLINK_DONE_REUSE, 7, m.param2, NULL, 0);
				sends(out, sizeof(out), 200, to + 1);
				continue;
			}
			if (m.param1 != OUR_CHANNEL || piece != sizeof(q) || offered[to] == 0 || (m.param2 != 100 && m.param2 != 101)) {
				wrong++;
				continue;
			}
			says(GLINK_DONE_REUSE, 7, m.param2, NULL, 0);
			if (q.owner != 32778 || q.type != 1 || (q.opcode != 0x30 && q.opcode != 0x32)) {
				not_questions++;
				continue;
			}
			questions++;
			if (closes_after_a_while && questions > 60) {
				says(GLINK_CLOSE, 7, 0, NULL, 0);
				return NULL;
			}
			if (questions % 7 == 0) {       /* others' messages come between: a notice, the port's */
				sends(&(struct battmgr_message){ 32778, 2, 7, { 0, 0, 0 } }, 16, 16, to + 1);
				to = next++ % OUR_INTENTS;
				sends(&(struct battmgr_message){ 32779, 1, 0x30, { 4, 1, 0 } }, 24, 24, to + 1);
				to = next++ % OUR_INTENTS;
			}
			q.words[0] = q.words[1];
			q.words[1] = value_of(q.opcode, q.words[1]);
			q.words[2] = refuses == (int)q.words[0] && q.opcode == 0x30;
			sends(&q, sizeof(q), ++answered % 5 == 0 ? 16 : sizeof(q), to + 1);
		}
	}
}

static uint32_t
item(uint32_t *at, uint16_t number, uint32_t size)
{
	struct smem_entry e = { SMEM_CANARY, number, size, 0, 0, 0 };
	uint32_t where = PARTITION + *at + sizeof(e);

	memcpy(area + PARTITION + *at, &e, sizeof(e));
	*at += (uint32_t)sizeof(e) + size;
	return where;
}

static void
phone(const char *arguments)
{
	struct smem_table table = { { '$', 'T', 'O', 'C' }, 1, 1, { 0 } };
	struct smem_table_entry entry = { PARTITION, PARTITION_SIZE, 0, 0, no_partition ? 3 : 19, 64, { 0 } };
	struct smem_partition header = { { '$', 'P', 'R', 'T' }, 0, 19, PARTITION_SIZE, 0, PARTITION_SIZE, { 0 } };
	uint32_t at = sizeof(header);
	pthread_t thread;

	board = "pandora";
	boot_args = arguments;
	memcpy(area + AREA - 0x1000, &table, sizeof(table));
	memcpy(area + AREA - 0x1000 + sizeof(table), &entry, sizeof(entry));
	(void)item(&at, 421, 64);
	descriptor_at = item(&at, 478, 32);
	ours_at = item(&at, 479, OURS_SIZE);
	theirs_at = item(&at, 480, THEIRS_SIZE);
	header.free_uncached = at;
	memcpy(area + PARTITION, &header, sizeof(header));
	if (spoken_to || spoken_to_and_read) {
		their_set(GLINK_OUR_HEAD, 8);
		their_set(GLINK_OUR_TAIL, 8);
		says(GLINK_VERSION, 1, 1, NULL, 0);
		says(GLINK_VERSION_ACK, 1, 1, NULL, 0);
		their_set(GLINK_THEIR_TAIL, spoken_to_and_read ? 16 : 0);
	}
	tlmm_model_at(0x0f100000);
	model.after_write = changed;
	model.cfg[52] = model.cfg[53] = 1u << 2 | 3u;
	lines();
	device.was_sda = device.was_scl = true;
	{
		static const struct { uint8_t at; int value; } is[] = { { 0x06, 3162 }, { 0x08, 4021 }, { 0x0c, -612 }, { 0x10, 4400 },
			{ 0x12, 6150 }, { 0x2a, 12 }, { 0x2c, 71 }, { 0x3c, 6300 } };

		for (unsigned i = 0; i < sizeof(is) / sizeof(is[0]); i++) {
			device.reg[is[i].at] = (uint8_t)is[i].value;
			device.reg[is[i].at + 1] = (uint8_t)(is[i].value >> 8);
		}
	}
	if (strstr(arguments, "soccp=2") != NULL) {
		pthread_create(&thread, NULL, the_soccp, NULL);
	}
}

static bool
within(unsigned ms, volatile unsigned *what, unsigned at_least)
{
	for (; ms > 0 && *what < at_least; ms--) {
		usleep(1000);
	}
	return *what >= at_least;
}

#define logged(text)    (strstr(log_text, (text)) != NULL)

static void
only_questions(void)
{
	CHECK(not_questions == 0 && wrong == 0 && mapped_elsewhere == 0, "only questions, whole ones: %u others, %u wrong", not_questions, wrong);
}

static void
tells_ios(void)
{
	phone("soccp=2");
	CHECK(!hakios_soccp_battery_speaks(), "not before it did");
	hakios_soccp_battery_init();
	CHECK(within(20000, &reports, 2), "two reports: %u: %s", reports, log_text);
	CHECK(last.percent_hundredths == 5630 && last.voltage_uv == 3871000 && last.current_ua == -412000 && last.temperature_hundredths == 3120,
	    "%d, %d uV, %d uA, %d", last.percent_hundredths, last.voltage_uv, last.current_ua, last.temperature_hundredths);
	CHECK(last.present == 1 && last.external == 1 && last.status == 2, "%d %d %d", last.present, last.external, last.status);
	CHECK(last.charge_uah == 3500000 && last.full_uah == 6100000 && last.design_uah == 6300000 && last.cycles == 41, "%d %d %d %d",
	    last.charge_uah, last.full_uah, last.design_uah, last.cycles);
	CHECK(last.usb_type == 4 && last.usb_voltage_uv == 5012000 && last.usb_current_ua == 1480000, "the port: %d %d %d", last.usb_type,
	    last.usb_voltage_uv, last.usb_current_ua);
	CHECK(hakios_soccp_battery_speaks(), "and the voltage's guess gives way");
	only_questions();
}

/* (a 17 Pro's marks as they were found: 0x8 and 0x8, 0 and 0x10) */
static void
after_the_boot_loader(void)
{
	spoken_to = true;
	tells_ios();
	CHECK(logged("read to 0x8, written to 0x8; its queue read to 0, written to 0x10"), "%s", log_text);
}

static void
after_one_that_read(void)
{
	spoken_to_and_read = true;
	tells_ios();
}

static void
the_other_list(void)
{
	temperature_at = 13;
	phone("soccp=2");
	hakios_soccp_battery_init();
	CHECK(within(10000, &reports, 1), "a report: %s", log_text);
	CHECK(last.temperature_hundredths == 3120 && last.charge_uah == 3500000 && last.full_uah == 6100000 && last.cycles == 41, "one later: %d %d %d %d",
	    last.temperature_hundredths, last.charge_uah, last.full_uah, last.cycles);
	only_questions();
}

static void
only_looked_at(void)
{
	uint8_t *before = malloc(AREA);

	phone("soccp=1");
	memcpy(before, area, AREA);
	hakios_soccp_battery_init();
	usleep(300000);
	CHECK(memcmp(before, area, AREA) == 0 && doorbells[0x0c / 4] == 0, "nothing written");
	CHECK(logged("478(32)") && logged("479(2048)") && reports == 0, "its items said: %s", log_text);
	free(before);
}

static void
off_by_default(void)
{
	phone("");
	hakios_soccp_battery_init();
	usleep(100000);
	CHECK(log_text[0] == 0 && reports == 0, "nothing: %s", log_text);
}

static void
does_not_answer(void)
{
	silent_soccp = true;
	phone("soccp=2");
	hakios_soccp_battery_init();
	usleep(9000000);
	CHECK(logged("NOT AGREED") && reports == 0 && !hakios_soccp_battery_speaks(), "given up: %s", log_text);
}

static void
opens_none(void)
{
	opens_nothing = true;
	phone("soccp=2");
	hakios_soccp_battery_init();
	usleep(9000000);
	CHECK(logged("opened by us only") && reports == 0, "said: %s", log_text);
}

static void
no_shared_memory(void)
{
	no_partition = true;
	phone("soccp=2");
	hakios_soccp_battery_init();
	usleep(300000);
	CHECK(logged("left alone") && doorbells[0x0c / 4] == 0 && reports == 0, "said: %s", log_text);
}

static void
one_refused(void)
{
	refuses = 9;                    /* (the current: a round without it is no report) */
	phone("soccp=2");
	hakios_soccp_battery_init();
	usleep(3000000);
	CHECK(reports == 0 && logged("NO ANSWER to all of") && !hakios_soccp_battery_speaks(), "no half report: %s", log_text);
	only_questions();
}

static void
not_believed(void)
{
	nonsense = true;
	phone("soccp=2");
	hakios_soccp_battery_init();
	usleep(3000000);
	CHECK(reports == 0 && logged("not believed"), "12 uV is no battery: %s", log_text);
}

static void
closed_on_us(void)
{
	closes_after_a_while = true;
	phone("soccp=2");
	hakios_soccp_battery_init();
	CHECK(within(10000, &reports, 1), "a report first: %s", log_text);
	usleep(14000000);
	CHECK(logged("closed the battery manager's channel") && logged("its voltage's again"), "and the end said: %s", log_text);
}

static void
only_read(void)
{
	only_questions();
	CHECK(device.writes == 0 && device.driven_high == 0, "the gauge is only read: %u, %u", device.writes, device.driven_high);
	CHECK(model.cfg[52] == (1u << 2 | 3u) && model.cfg[53] == (1u << 2 | 3u), "its pins given back: %#x %#x", model.cfg[52], model.cfg[53]);
}

/* a 17 Pro: the manager has the cable, the gauge the battery */
static void
xiaomis_and_the_gauge(void)
{
	xiaomi = true;
	phone("soccp=2 gauge=1");
	hakios_soccp_battery_init();
	CHECK(within(10000, &reports, 1), "a report: %s", log_text);
	CHECK(last.percent_hundredths == 7100 && last.voltage_uv == 4021000 && last.current_ua == -612000, "%d, %d uV, %d uA", last.percent_hundredths,
	    last.voltage_uv, last.current_ua);
	usleep(500000);                 /* (its line in the log comes after) */
	CHECK(last.temperature_hundredths == 3500 && logged("43.0 C") && logged("4400 of 6150"), "43 degrees, 35 told: %d: %s",
	    last.temperature_hundredths, log_text);
	CHECK(last.external == 1 && last.status == 3 && last.usb_voltage_uv == 5012000 && last.usb_current_ua == 480000, "in, and not charging: %d %d %d",
	    last.external, last.status, last.usb_voltage_uv);
	CHECK(last.charge_uah == 4400000 && last.full_uah == 6150000 && last.design_uah == 6300000 && last.cycles == 12, "%d %d %d %d", last.charge_uah,
	    last.full_uah, last.design_uah, last.cycles);
	CHECK(hakios_soccp_battery_speaks(), "the voltage's guess gives way");
	CHECK(samples == 0, "no figures for the idle measurement unless it measures");
	sampling = true;
	usleep(3000000);
	sampling = false;
	CHECK(samples >= 1 && sampled[0] == 5012 && sampled[1] == 480 && sampled[2] == 4021 && sampled[3] == -612, "%u: %d mV %d mA, %d mV %d mA",
	    samples, sampled[0], sampled[1], sampled[2], sampled[3]);
	{
		unsigned before = reports;

		bus_uv = 0;             /* the cable comes out: told within a second or two, not at the next round */
		CHECK(within(4000, &reports, before + 1), "told at once");
		CHECK(last.external == 0 && last.status == 2 && last.usb_voltage_uv == 0, "out: %d %d", last.external, last.status);
	}
	CHECK(!logged("the battery's properties"), "the other list is not asked: %s", log_text);
	CHECK(pack_told == 430, "the guard against heat has the gauge's, not the manager's: %d", pack_told);
	only_read();
}

/* the manager alone knows no percentage: the voltage's stays */
static void
no_gauge(void)
{
	xiaomi = true;
	device.absent = true;
	phone("soccp=2 gauge=1");
	hakios_soccp_battery_init();
	usleep(4000000);
	CHECK(reports == 0 && !hakios_soccp_battery_speaks() && logged("gauge: no answer") && logged("charge manager: status 1"), "%s", log_text);
	CHECK(pack_told == 70, "the guard against heat has the manager's, for want of the gauge: %d", pack_told);
	only_read();
}

static void
the_gauge_alone(void)
{
	silent_soccp = true;
	phone("soccp=2 gauge=1");
	device.reg[0x0c] = 0xe8;        /* + 1000 mA */
	device.reg[0x0d] = 0x03;
	hakios_soccp_battery_init();
	CHECK(within(20000, &reports, 1), "a report: %s", log_text);
	CHECK(last.percent_hundredths == 7100 && last.external == 1 && last.status == 1, "%d %d %d", last.percent_hundredths, last.external, last.status);
	CHECK(pack_told == 430, "the guard against heat has the gauge's: %d", pack_told);
	only_read();
}

/*
 * On the phone (2026-12-22): the gauge holds the clock after a register's number until it has the register ready. A start made
 * without waiting for it is none: the gauge took the read's address for data to WRITE, and what was "read" was our own silence
 */
static void
the_gauge_takes_its_time(void)
{
	xiaomi = true;
	phone("soccp=2 gauge=1");
	device.prepares = 150;          /* (looks at the clock, 5 us each) */
	hakios_soccp_battery_init();
	CHECK(within(10000, &reports, 1), "a report: %s", log_text);
	CHECK(last.percent_hundredths == 7100 && last.voltage_uv == 4021000, "%d, %d uV", last.percent_hundredths, last.voltage_uv);
	only_read();
}

/* ... and one that never lets the clock go: given up, with nothing said to it that it could take for a write */
static void
the_gauge_holds_the_clock(void)
{
	xiaomi = true;
	phone("soccp=2 gauge=1");
	device.prepares = 1000000000;
	hakios_soccp_battery_init();
	usleep(4000000);
	CHECK(reports == 0 && logged("gauge: no answer"), "%s", log_text);
	CHECK(device.writes == 0 && device.driven_high == 0, "nothing written: %u", device.writes);
}

/* not a battery's figures */
static void
a_gauge_gone_mad(void)
{
	xiaomi = true;
	phone("soccp=2 gauge=1");
	device.reg[0x2c] = 0xff;
	device.reg[0x2d] = 0xff;
	hakios_soccp_battery_init();
	usleep(4000000);
	CHECK(reports == 0 && logged("gauge: not believed"), "%s", log_text);
	only_read();
}

#ifndef CHARGE_CONTROL_TEST
int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "tells_ios", tells_ios }, { "after_the_boot_loader", after_the_boot_loader },
		{ "after_one_that_read", after_one_that_read }, { "the_other_list", the_other_list }, { "only_looked_at", only_looked_at },
		{ "off_by_default", off_by_default }, { "does_not_answer", does_not_answer }, { "opens_none", opens_none },
		{ "no_shared_memory", no_shared_memory }, { "one_refused", one_refused }, { "not_believed", not_believed },
		{ "closed_on_us", closed_on_us }, { "xiaomis_and_the_gauge", xiaomis_and_the_gauge }, { "no_gauge", no_gauge },
		{ "the_gauge_alone", the_gauge_alone }, { "a_gauge_gone_mad", a_gauge_gone_mad },
		{ "the_gauge_takes_its_time", the_gauge_takes_its_time }, { "the_gauge_holds_the_clock", the_gauge_holds_the_clock },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			/* the driver's own lines are not the test's result */
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-26s %s\n", argv[1], failures ? "FAILED" : "ok");
			fflush(NULL);
			_exit(failures ? 1 : 0);
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
#endif
