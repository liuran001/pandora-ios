/*
 * The battery of an SM8850 phone as its charger's own processor tells it (boot-arg soccp=N). 2026-12-22, for pandora.
 *
 * On this SoC the fuel gauge, the charging and the USB-C port are managed by a processor of their own, the SoCCP, which the boot
 * chain starts and which goes on by itself whatever system runs. Android only asks it how things are (qti_battery_charger.c over
 * pmic_glink.c), over GLINK in shared memory, on the channel PMIC_RTR_SOCCP_APPS. Until now this system had only the cell's
 * voltage (vbat.c), and from it a guess: no current, no temperature, and a percentage that jumps with the load.
 *
 *   soccp=1    looked at only: the shared memory between us and it, its items, what waits unread
 *   soccp=2    ... and asked: the link's versions, the channel, and every 10 s the battery and the USB port. What it says goes to
 *              iOS's power source (hakios_battery_report()); vbat.c gives way while it speaks
 *   gauge=1    (with soccp=2) the battery's fuel gauge read as well, by hand on its I2C pins: a phone whose gauge is on GPIO 52 and 53
 *   charge=N   (with both) the charging controlled: charge_control.h has what it does, and all that is ever written
 *
 * Without charge= only GETS are ever sent: no limit, no current, no charging switched on or off, no notice asked for. All in one
 * thread, which looks at the queue itself: no interrupt is taken.
 *
 * What is known, and from where: the partition for processors 0 and 19, items 478 to 480, IPCC client 13 signal 0 (the SM8850
 * device tree's remoteproc_soccp and its glink-edge); that the boot loader has already said its version there, was answered, and
 * read none of it (a 17 Pro, 2026-12-22: 8 bytes written and read, 16 waiting): its marks are gone on from, for the SoCCP does not
 * set its own back when ours are, and a head of 0 before its tail of 8 is a full queue; that the channel is opened by the SoCCP after that, and answers
 * the battery manager's messages (owner 32778) as the audio DSP's did on older SoCs (another SM8850 device's port of XNU,
 * github.com/mzakamin-hub/UniXNU-iceland, reads its battery this way). The properties' numbers are Linux's qcom_battmgr.c's; on one
 * phone's firmware the temperature came one later than there (sm8850_dsp.c), so both are read and the plausible one is taken.
 *
 * Xiaomi's firmware does not know those questions (a 17 Pro, 2026-12-22: only number 0 was answered, with nothing in it). It has
 * a charge manager of Xiaomi's own ("MCA") on the same channel and owner, with questions of its own: what Android sends is in
 * the phone's mca_adsp_glink.ko (the message) and mca_qcom_subpmic_proxy.ko (the properties' numbers, which are NOT those of a
 * Xiaomi 15: 0x2026 is the pack's voltage there and something else here). An opcode of 1 reads, 2 writes.
 * Asked first; the other list is for firmware that does not answer it.
 *
 * That manager does not know the percentage: on these phones the fuel gauge is a part of its own on the application processor's
 * I2C, read with boot-arg gauge=1 (fuel_gauge.h). With it iOS gets the gauge's own percentage, current, temperature and cycles.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "glink_queue.h"
#include "smem.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

#define HAKIOS_MMIO_SYNC                        /* (the gauge's two lines: a level is out before its time is waited) */
#include "mmio.h"

static vm_offset_t tlmm;
#define HAKIOS_TLMM tlmm
#include "tlmm.h"
/* (the pins' strong pull-up, 2.2 kOhm, as Android has them: there is no resistor on the board) */
static uint32_t gauge_cfg_more = 1u << 13;
#define I2C_GPIO_CFG_MORE       gauge_cfg_more
#define I2C_GPIO_HELD_MOST      2000            /* (10 ms: TI's gauges hold the clock while they work) */
#include "i2c_gpio.h"
#include "fuel_gauge.h"
#include "charge_policy.h"              /* CHARGER_* */

#define SOCCP_SMEM              0x81d00000u     /* qcom,smem of this SoC: where, how long */
#define SOCCP_SMEM_SIZE         0x00200000u
#define SOCCP_IPCC              0x01106000u     /* qcom,ipcc: what the processors ring each other through */
#define SOCCP_IPCC_SEND         0x0c
#define SOCCP_RING              (13u << 16 | 0) /* its client number there, the signal of GLINK */
#define HOST_US                 0
#define HOST_SOCCP              19
#define ITEM_DESCRIPTOR         478
#define ITEM_OUR_QUEUE          479
#define ITEM_THEIR_QUEUE        480

#define CHANNEL_NAME            "PMIC_RTR_SOCCP_APPS"
#define OUR_CHANNEL             1               /* our number for it */
#define INTENT_REUSE            1u              /* GLINK's one feature: a buffer offered once is used again */
#define OUR_INTENTS             4               /* buffers for what it sends */
#define INTENT_SIZE             0x400u
#define THEIR_INTENTS           32

#define BATTMGR_OWNER           32778
#define BATTMGR_REQUEST         1
#define BATTERY_GET             0x30
#define USB_GET                 0x32
#define ROUND_SECONDS           10
#define ANSWER_MS               1000

#define MCA_READ                1               /* the opcodes */
#define MCA_WRITE               2
/* The PMIC's own states: 0 inhibited, 1 trickle, 2 before, 3 full on, 4 taper, 5 done, 6 paused, 7 off. (Taken for Linux's numbers
 * until 2026-12-24: taper was shown as full.) qcom_subpmic_is_charge_done() of this phone's mca_qcom_subpmic_proxy.ko compares with 5 */
#define MCA_CHARGE_STATUS       0x2001
#define MCA_CHARGE_DONE         5
#define MCA_CHARGE_TYPE         0x2002
#define MCA_INPUT_LIMIT         0x2008
#define MCA_PACK_VOLTAGE        0x2027
#define MCA_PACK_CURRENT        0x2028
#define MCA_PACK_TEMPERATURE    0x202b
#define MCA_USB_ONLINE          0x20001         /* (not the type, as it was logged at first: that is 0x2000c, charge_control.h) */
#define MCA_BUS_VOLTAGE         0x20002         /* uV */
#define MCA_BUS_CURRENT         0x20004
#define MCA_ROOM                256

#define GAUGE_PIN_SDA           52
#define GAUGE_PIN_SCL           53
#define WARMEST_TOLD            3500            /* (see tell_ios()) */

struct battmgr_message {
	uint32_t owner, type, opcode;
	uint32_t words[3];                      /* asked: battery, property, value; answered: property, value, result */
};

static struct {
	vm_offset_t memory, ipcc;
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	uint32_t features, their_channel;
	bool agreed, asked, acked, open, broken;
	uint32_t sent, heard;
	struct {
		uint32_t id, size;
		bool there, lent;
	} intent[THEIR_INTENTS];
	uint8_t buffer[OUR_INTENTS][INTENT_SIZE];
	uint32_t fill[OUR_INTENTS];
	struct battmgr_message answer;          /* the last whole message of the battery manager's */
	uint32_t answer_value;                  /* ... and, of Xiaomi's charge manager's, the word after it ... */
	uint8_t answer_data[7 * 16];            /* ... with what follows, as far as a charger's offers go */
	uint32_t question;                      /* the number of the last question to that manager */
	bool xiaomi;                            /* it answers them */
	uint32_t answers, notices, others;
} soccp;

static uint64_t spoke_at;                       /* when it last answered all of a round (mach time; 0: never) */

/*
 * What is at the USB port, for usb_console.c: the last round's word, in one so that it is of one piece (a count of the readings, above
 * bit 7: there is power, above the type as the charge manager counts them, CHARGER_*). Only with soccp=N; ROUND_SECONDS old at most.
 */
static uint32_t usb_source;

bool
hakios_usb_source(uint32_t *type, uint32_t *reading)
{
	uint32_t is = __atomic_load_n(&usb_source, __ATOMIC_ACQUIRE);

	*type = is & 0x7f;
	*reading = is >> 8;
	return (is & 0x80) != 0;
}

static void
usb_source_is(bool power, uint32_t type)
{
	__atomic_store_n(&usb_source, ((usb_source >> 8) + 1) << 8 | (power ? 0x80 : 0) | (type < CHARGER_TYPES ? type : CHARGER_UNKNOWN),
	    __ATOMIC_RELEASE);
}

/* true while the SoCCP's own readings reach iOS (the last less than half a minute ago): vbat.c's guess is then not handed on */
bool
hakios_soccp_battery_speaks(void)
{
	uint64_t at = __atomic_load_n(&spoke_at, __ATOMIC_RELAXED), ns;

	if (at == 0) {
		return false;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - at, &ns);
	return ns < 3ull * ROUND_SECONDS * NSEC_PER_SEC;
}

/* what was written before is there for the other processor before what is written after (and read, as it wrote it) */
static inline void
in_order(void)
{
#if defined(__arm64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif
}

static uint32_t
mark(uint32_t which)
{
	return rd(soccp.memory + soccp.descriptor + which);
}

static void
set_mark(uint32_t which, uint32_t value)
{
	in_order();
	wr(soccp.memory + soccp.descriptor + which, value);
	in_order();
}

/* a message into our queue, and the doorbell: false, and nothing sent, when there is no room */
static bool
put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	uint32_t head = mark(GLINK_OUR_HEAD), padded = (first_length + second_length + 7) & ~7u;

	if (soccp.broken || glink_queue_room(head, mark(GLINK_OUR_TAIL), soccp.ours_size) < padded) {
		return false;
	}
	(void)glink_queue_put((volatile uint8_t *)(soccp.memory + soccp.ours), soccp.ours_size, head, first, first_length, second,
	    second_length);
	set_mark(GLINK_OUR_HEAD, glink_queue_after(head, padded, soccp.ours_size));
	wr(soccp.ipcc + SOCCP_IPCC_SEND, SOCCP_RING);
	soccp.sent++;
	return true;
}

static void
tell(uint16_t command, uint32_t param1, uint32_t param2, const void *more, uint32_t length)
{
	struct glink_message m = { command, (uint16_t)param1, param2 };

	if (!put(&m, sizeof(m), more, length)) {
		say("soccp: no room for a message (%u %u %#x): the link is given up\n", command, param1, param2);
		soccp.broken = true;
	}
}

static void
peek(uint32_t offset, void *to, uint32_t count)
{
	glink_queue_peek((const volatile uint8_t *)(soccp.memory + soccp.theirs), soccp.theirs_size, mark(GLINK_THEIR_TAIL), offset, to,
	    count);
}

static void
open_ours(void)
{
	char name[(sizeof(CHANNEL_NAME) + 7) & ~7u] = CHANNEL_NAME;

	soccp.asked = true;
	tell(GLINK_OPEN, OUR_CHANNEL, sizeof(CHANNEL_NAME), name, sizeof(name));
}

/* a whole message has come on the channel */
static void
received(const uint8_t *data, uint32_t length)
{
	struct battmgr_message m = { 0 };

	memcpy(&m, data, MIN(length, sizeof(m)));
	if (length < 12 || m.owner != BATTMGR_OWNER) {
		soccp.others++;                  /* (the USB-C port's, and the display's over it: not this driver's) */
	} else if (m.type != BATTMGR_REQUEST) {
		if (soccp.notices++ < 4) {
			say("soccp: a notice of the battery manager's: opcode %#x, %u bytes\n", m.opcode, length);
		}
	} else if (length >= sizeof(m)) {
		soccp.answer = m;
		memset(soccp.answer_data, 0, sizeof(soccp.answer_data));
		memcpy(soccp.answer_data, data + sizeof(m), MIN(length - sizeof(m), sizeof(soccp.answer_data)));
		memcpy(&soccp.answer_value, soccp.answer_data, 4);
		soccp.answers++;
	}
}

/* what waits in its queue, taken and answered */
static void
listen(void)
{
	while (!soccp.broken) {
		struct glink_message m;
		uint32_t piece[2] = { 0, 0 };
		uint32_t unread = glink_queue_unread(mark(GLINK_THEIR_HEAD), mark(GLINK_THEIR_TAIL), soccp.theirs_size), length, id;
		uint64_t whole;
		char name[32] = { 0 };
		uint32_t offered[2 * 8];

		if (unread < sizeof(m)) {
			return;
		}
		in_order();
		peek(0, &m, sizeof(m));
		if (m.command == GLINK_DATA || m.command == GLINK_DATA_MORE) {
			if (unread < 16) {
				return;
			}
			peek(8, piece, sizeof(piece));
		}
		whole = glink_message_length(&m, piece[0]);
		if (whole > soccp.theirs_size - 8 || m.command > GLINK_SIGNALS || m.command == 10) {
			say("soccp: a message that cannot be one (%u %u %#x, %llu bytes): nothing more is read\n", m.command, m.param1, m.param2,
			    whole);
			soccp.broken = true;
			return;
		}
		if (unread < whole) {
			return;                 /* (its rest is on the way) */
		}
		length = (uint32_t)whole;
		soccp.heard++;
		switch (m.command) {
		case GLINK_OPEN:
			peek(sizeof(m), name, MIN(m.param2, sizeof(name) - 1));
			break;
		case GLINK_INTENT:
			for (uint32_t i = 0; m.param1 == soccp.their_channel && i < m.param2; i++) {
				int at = -1;

				peek(sizeof(m) + 8 * i, offered, 8);    /* its size, its number */
				for (int n = THEIR_INTENTS - 1; n >= 0; n--) {
					if (!soccp.intent[n].there || soccp.intent[n].id == offered[1]) {
						at = n;
						if (soccp.intent[n].there) {
							break;
						}
					}
				}
				if (at >= 0) {
					soccp.intent[at].id = offered[1];
					soccp.intent[at].size = offered[0];
					soccp.intent[at].there = true;
					soccp.intent[at].lent = false;
				}
			}
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE:
			id = m.param2 - 1;
			if (m.param1 != soccp.their_channel || id >= OUR_INTENTS || piece[0] > INTENT_SIZE - soccp.fill[id]) {
				say("soccp: %u bytes on channel %u for buffer %u: not what was offered, dropped\n", piece[0], m.param1, m.param2);
				break;
			}
			peek(16, soccp.buffer[id] + soccp.fill[id], piece[0]);
			soccp.fill[id] += piece[0];
			break;
		default:
			break;
		}
		set_mark(GLINK_THEIR_TAIL, glink_queue_after(mark(GLINK_THEIR_TAIL), length, soccp.theirs_size));

		switch (m.command) {
		case GLINK_VERSION:
			if (m.param1 == GLINK_VERSION_1) {
				soccp.features &= m.param2;
			}
			tell(GLINK_VERSION_ACK, GLINK_VERSION_1, soccp.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			if (m.param1 == GLINK_VERSION_1 && m.param2 == soccp.features) {
				soccp.agreed = true;
			} else if (m.param1 != 0) {
				soccp.features &= m.param2;
				tell(GLINK_VERSION, GLINK_VERSION_1, soccp.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			if (strcmp(name, CHANNEL_NAME) != 0) {
				say("soccp: it opens \"%s\" too: not this driver's, left\n", name);
				break;
			}
			soccp.their_channel = m.param1;
			tell(GLINK_OPEN_ACK, m.param1, 0, NULL, 0);
			if (!soccp.asked) {
				open_ours();
			}
			break;
		case GLINK_OPEN_ACK:
			soccp.acked = soccp.acked || m.param1 == OUR_CHANNEL;
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			for (unsigned n = 0; m.param1 == soccp.their_channel && n < THEIR_INTENTS; n++) {
				if (soccp.intent[n].there && soccp.intent[n].id == m.param2) {
					soccp.intent[n].lent = false;
					soccp.intent[n].there = m.command == GLINK_DONE_REUSE;
				}
			}
			break;
		case GLINK_INTENT_REQUEST:
			tell(GLINK_INTENT_REQUEST_ACK, OUR_CHANNEL, 0, NULL, 0);        /* (all there are were offered) */
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE:
			id = m.param2 - 1;
			if (m.param1 == soccp.their_channel && id < OUR_INTENTS && piece[1] == 0) {
				received(soccp.buffer[id], soccp.fill[id]);
				soccp.fill[id] = 0;
				tell(GLINK_DONE_REUSE, OUR_CHANNEL, m.param2, NULL, 0);
			}
			break;
		case GLINK_READ_NOTIFY:
			wr(soccp.ipcc + SOCCP_IPCC_SEND, SOCCP_RING);
			break;
		case GLINK_CLOSE:
			tell(GLINK_CLOSE_ACK, m.param1, 0, NULL, 0);
			if (m.param1 == soccp.their_channel) {
				say("soccp: it closed the battery manager's channel\n");
				soccp.broken = true;
			}
			break;
		default:
			break;
		}
		if (soccp.their_channel != 0 && soccp.acked && !soccp.open && !soccp.broken) {
			soccp.open = true;
			for (uint32_t i = 0; i < OUR_INTENTS; i++) {
				uint32_t offer[2] = { INTENT_SIZE, i + 1 };

				tell(GLINK_INTENT, OUR_CHANNEL, 1, offer, sizeof(offer));
			}
		}
	}
}

/* a question sent, and the answer to it waited for: the one with this opcode and property (and number, when it has one) */
static bool
ask(const void *question, uint32_t size, uint32_t opcode, uint32_t property, uint32_t number)
{
	struct {
		struct glink_message m;
		uint32_t size, left;
	} head = { { GLINK_DATA, OUR_CHANNEL, 0 }, size, 0 };
	uint32_t before = soccp.answers;
	int buffer = -1;

	for (unsigned ms = 0; ms < 2 * ANSWER_MS; ms++) {
		listen();
		if (!soccp.open || soccp.broken) {
			return false;
		}
		if (buffer < 0) {
			for (int n = 0; n < THEIR_INTENTS; n++) {
				if (soccp.intent[n].there && !soccp.intent[n].lent && soccp.intent[n].size >= size &&
				    (buffer < 0 || soccp.intent[n].size < soccp.intent[buffer].size)) {
					buffer = n;
				}
			}
			if (buffer >= 0) {
				before = soccp.answers;
				soccp.intent[buffer].lent = true;
				head.m.param2 = soccp.intent[buffer].id;
				if (!put(&head, sizeof(head), question, size)) {
					soccp.intent[buffer].lent = false;
					return false;
				}
				ms = ANSWER_MS;         /* (a second for the answer, however long a buffer took) */
			} else if (ms == ANSWER_MS) {
				return false;           /* it offers none */
			}
		} else if (soccp.answers != before) {
			before = soccp.answers;
			if (soccp.answer.opcode == opcode && soccp.answer.words[0] == property &&
			    ((opcode != MCA_READ && opcode != MCA_WRITE) || soccp.answer.words[2] == number)) {
				return true;
			}
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

/* one property of Qualcomm's battery manager */
static bool
ask_for(uint32_t opcode, uint32_t property, uint32_t *value)
{
	const struct battmgr_message q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, { 0, property, 0 } };

	if (!ask(&q, sizeof(q), opcode, property, 0)) {
		return false;
	}
	*value = soccp.answer.words[1];
	return soccp.answer.words[2] == 0;
}

/* one property of Xiaomi's charge manager: its number and the question's, and room; answered with both, a result between them, and data */
static bool
mca_ask(uint32_t opcode, uint32_t property, const void *data, uint32_t size)
{
	struct {
		uint32_t owner, type, opcode, property, number;
		uint8_t room[MCA_ROOM];
	} q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, property, ++soccp.question, { 0 } };

	if (data != NULL) {
		memcpy(q.room, data, MIN(size, sizeof(q.room)));
	}
	return ask(&q, sizeof(q), opcode, property, q.number) && soccp.answer.words[1] == 0;
}

static bool
mca_read(uint32_t property, uint32_t *value)
{
	bool good = mca_ask(MCA_READ, property, NULL, 0);

	*value = good ? soccp.answer_value : *value;
	return good;
}

/* ... one of more than a word */
static bool
mca_read_all(uint32_t property, void *to, uint32_t size)
{
	bool good = size <= sizeof(soccp.answer_data) && mca_ask(MCA_READ, property, NULL, 0);

	if (good) {
		memcpy(to, soccp.answer_data, size);
	}
	return good;
}

/* ... and one changed: true once the manager has answered that it took it. Only charge_control.h writes */
static bool
mca_write(uint32_t property, const void *data, uint32_t size)
{
	return mca_ask(MCA_WRITE, property, data, size);
}

/* the battery's properties, by the number this phone's firmware has them under */
static struct {
	uint32_t temperature, charge, cycles, design, full;
} number = { 12, 14, 15, 16, 17 };

/* every property once, for the log; and whether the temperature and those after it come one later than in Linux's list */
static void
look_at_the_list(void)
{
	uint32_t v[24] = { 0 }, there = 0;
	char line[300];
	int n = 0;

	for (uint32_t p = 0; p < 24 && !soccp.broken; p++) {
		if (ask_for(BATTERY_GET, p, &v[p])) {
			there |= 1u << p;
			n += scnprintf(line + n, sizeof(line) - (size_t)n, " %u:%d", p, (int)v[p]);
		}
	}
	say("soccp: the battery's properties:%s\n", n ? line : " none answered");
	/* (13 is Linux's "technology", a number under 10, or, one later, the temperature in hundredths of a degree) */
	if ((there & 1u << 13) && (int32_t)v[13] >= 500 && (int32_t)v[13] <= 9000 &&
	    !((there & 1u << 12) && (int32_t)v[12] >= 500 && (int32_t)v[12] <= 9000)) {
		number.temperature = 13;
		number.charge = 15;
		number.cycles = 16;
		number.design = 17;
		number.full = 18;
	}
	n = 0;
	for (uint32_t p = 0; p < 12 && !soccp.broken; p++) {
		uint32_t value;

		if (ask_for(USB_GET, p, &value)) {
			n += scnprintf(line + n, sizeof(line) - (size_t)n, " %u:%d", p, (int)value);
		}
	}
	say("soccp: the USB port's:%s\n", n ? line : " none answered");
}

extern void hakios_thermal_battery(int32_t tenths);     /* board/thermal.c */

extern bool hakios_idle_probe_sampling(void);            /* board/idle_probe.c */
extern void hakios_idle_probe_sample(int32_t in_mv, int32_t in_ma, int32_t mv, int32_t ma);

static struct i2c_gpio gauge_bus = { .sda = GAUGE_PIN_SDA, .scl = GAUGE_PIN_SCL };
static uint32_t warmest = WARMEST_TOLD;

#include "charge_control.h"

/* the gauge's reading, if there is one to be believed */
static bool
look_at_the_gauge(struct gauge_reading *g)
{
	static unsigned missed;
	bool good;

	if (tlmm == 0) {
		return false;
	}
	good = gauge_read(&gauge_bus, g);
	if (good && gauge_believed(g)) {
		missed = 0;
		return true;
	}
	if (missed++ < 3) {
		if (good) {
			say("gauge: not believed: %d %%, %d mV, %d mA, %d (hundredths of a degree), %d of %d mAh\n", g->percent, g->mv, g->ma,
			    g->temperature_hundredths, g->left_mah, g->full_mah);
		} else {
			say("gauge: no answer at %#x on pins %u (%#x, level %u) and %u (%#x, level %u)\n", GAUGE_ADDRESS, gauge_bus.sda,
			    rd(GPIO_CFG(gauge_bus.sda)), i2c_gpio_level(gauge_bus.sda), gauge_bus.scl, rd(GPIO_CFG(gauge_bus.scl)),
			    i2c_gpio_level(gauge_bus.scl));
		}
	}
	return false;
}

/*
 * What iOS is told. The temperature at most 35 degrees (boot-arg soccp_warmest=, hundredths of a degree; 0: as it is): iOS judges a battery by an iPhone's,
 * and at the 43 to 45 degrees a Xiaomi's has while it charges and works it dims the display to almost black (seen on a Xiaomi 15 by
 * UniXNU-iceland's port). The log has the real one; the phone's own guard against heat is thermal.c's, and goes by the SoC's sensors.
 */
static void
tell_ios(struct hakios_battery_state *b)
{
	if (warmest != 0 && b->temperature_hundredths > (int32_t)warmest) {
		b->temperature_hundredths = (int32_t)warmest;
	}
	/* (first the time, then the report: vbat.c looks at the one before it makes the other) */
	__atomic_store_n(&spoke_at, mach_absolute_time(), __ATOMIC_RELAXED);
	hakios_battery_report(b);
}

/* the charge manager's and the gauge's round. The gauge alone is enough for a report; the manager alone is not: it has no percentage */
static bool
xiaomi_round(unsigned round)
{
	struct hakios_battery_state b = { .size = sizeof(b) };
	struct gauge_reading g = { 0 };
	uint32_t status = 0, type = 0, bus = 0, bus_current = 0, limit = 0, usb = 0, mv = 0, ma = 0, degrees = 0;
	static bool cable;
	bool gauge = look_at_the_gauge(&g), manager = soccp.xiaomi && mca_read(MCA_BUS_VOLTAGE, &bus) && mca_read(MCA_CHARGE_STATUS, &status);

	if (manager) {
		cable = bus > 4000000 || charge.running;        /* (the port is taken from the PMIC while the pump runs) */
		(void)mca_read(MCA_BUS_CURRENT, &bus_current);
		usb_source_is(cable, cable && mca_read(MCA_CHARGE_TYPE, &type) ? type : CHARGER_UNKNOWN);
	} else {
		usb_source_is(false, CHARGER_UNKNOWN);
	}
	/*
	 * The guard against heat goes by the pack's temperature too: the gauge's, which is also what HyperOS shows. The manager's is another
	 * place's, 4 to 11 degrees above it (seen: 50 beside the gauge's 38.7), so only for want of the gauge.
	 */
	if (gauge) {
		hakios_thermal_battery(g.temperature_hundredths / 10);
	} else if (manager && mca_read(MCA_PACK_TEMPERATURE, &degrees) && (int32_t)degrees > -40 && degrees < 120) {
		hakios_thermal_battery((int32_t)degrees * 10);
	}
	if (gauge) {
		b.percent_hundredths = g.percent * 100;
		b.voltage_uv = g.mv * 1000;
		b.current_ua = g.ma * 1000;
		b.temperature_hundredths = g.temperature_hundredths;
		b.charge_uah = g.left_mah * 1000;
		b.full_uah = g.full_mah * 1000;
		b.design_uah = g.design_mah * 1000;
		b.cycles = g.cycles;
		b.present = 1;
		/* (without the manager: charge going in says there is a charger) */
		b.external = soccp.xiaomi ? cable : g.ma > 0;
		b.status = !b.external ? 2 : g.percent == 100 || (manager && status == MCA_CHARGE_DONE) ? 4 : g.ma > 20 ? 1 : 3;
		b.usb_voltage_uv = b.external ? (int32_t)bus : 0;
		b.usb_current_ua = b.external ? (int32_t)bus_current : 0;
		tell_ios(&b);
	}
	if (round < 3 || round % 6 == 0) {
		if (soccp.xiaomi) {
			/* (for the log: what is not needed for the report, and in the units it comes in) */
			(void)(mca_read(MCA_CHARGE_TYPE, &type) && mca_read(MCA_INPUT_LIMIT, &limit) && mca_read(MCA_USB_ONLINE, &usb) &&
			    mca_read(MCA_PACK_VOLTAGE, &mv) && mca_read(MCA_PACK_CURRENT, &ma) && mca_read(MCA_PACK_TEMPERATURE, &degrees));
			say("soccp: the charge manager%s: status %u, type %u; USB online %u, bus %d, %d, limit %d; the pack %d, %d, %d\n",
			    manager ? "" : " DOES NOT ANSWER", status, type, usb, (int)bus, (int)bus_current, (int)limit, (int)mv, (int)ma,
			    (int)degrees);
		}
		if (gauge) {
			say("gauge: %d %%, %d mV, %d mA, %d.%d C, %d of %d mAh (%d as designed), %d cycles\n", g.percent, g.mv, g.ma,
			    g.temperature_hundredths / 100, (g.temperature_hundredths < 0 ? -1 : 1) * g.temperature_hundredths / 10 % 10, g.left_mah,
			    g.full_mah, g.design_mah, g.cycles);
		}
	}
	charge_round(gauge ? &g : NULL, manager, bus);
	return gauge || manager;
}

static void
battery_round(unsigned round)
{
	struct hakios_battery_state b = { .size = sizeof(b) };
	uint32_t capacity = 0, status = 0, present = 0, volt = 0, current = 0, temperature = 0, usb = 0;
	uint32_t limit = 0, port_volt = 0, port_current = 0, type = 0, extra = 0;
	bool good = ask_for(BATTERY_GET, 4, &capacity) && ask_for(BATTERY_GET, 0, &status) && ask_for(BATTERY_GET, 2, &present) &&
	    ask_for(BATTERY_GET, 7, &volt) && ask_for(BATTERY_GET, 9, &current) && ask_for(BATTERY_GET, number.temperature, &temperature) &&
	    ask_for(USB_GET, 0, &usb);

	/* (what is out of any battery's range is no reading: iOS goes on with the voltage's) */
	if (good && (capacity > 10000 || volt < 2000000 || volt > 6000000 || (int32_t)temperature < -4000 ||
	    (int32_t)temperature > 12000)) {
		say("soccp: not believed: capacity %u, %u uV, temperature %d\n", capacity, volt, (int)temperature);
		good = false;
	}
	if (good) {
		b.percent_hundredths = (int32_t)capacity;
		b.voltage_uv = (int32_t)volt;
		b.current_ua = (int32_t)current;
		b.temperature_hundredths = (int32_t)temperature;
		b.present = present != 0;
		b.external = usb != 0;
		b.status = (int32_t)status;
		if (ask_for(BATTERY_GET, number.charge, &extra)) {
			b.charge_uah = (int32_t)extra;
		}
		if (ask_for(BATTERY_GET, number.full, &extra)) {
			b.full_uah = (int32_t)extra;
		}
		if (ask_for(BATTERY_GET, number.design, &extra)) {
			b.design_uah = (int32_t)extra;
		}
		if (ask_for(BATTERY_GET, number.cycles, &extra)) {
			b.cycles = (int32_t)extra;
		}
		if (usb != 0) {
			(void)(ask_for(USB_GET, 1, &port_volt) && ask_for(USB_GET, 3, &port_current) && ask_for(USB_GET, 5, &limit) &&
			    ask_for(USB_GET, 6, &type));
			b.usb_type = (int32_t)type;
			b.usb_voltage_uv = (int32_t)port_volt;
			b.usb_current_ua = (int32_t)port_current;
		}
		/* (its numbers for the type are Linux's POWER_SUPPLY_USB_TYPE_*) */
		static const uint8_t types[] = { CHARGER_UNKNOWN, CHARGER_SDP, CHARGER_DCP, CHARGER_CDP, CHARGER_ACA, CHARGER_TYPEC, CHARGER_PD,
			CHARGER_PD, CHARGER_PPS };
		usb_source_is(usb != 0, type < sizeof(types) ? types[type] : CHARGER_UNKNOWN);
		tell_ios(&b);
	}
	if (round < 3 || round % 6 == 0 || !good) {
		say("soccp: %s %u.%02u %%, status %u, %d mV, %d mA, %d.%02d C; USB %s: type %u, %u mV, %u mA of %u allowed\n",
		    good ? "the battery:" : "NO ANSWER to all of:", capacity / 100, capacity % 100, status, (int)volt / 1000,
		    (int)current / 1000, (int)temperature / 100, (int)temperature % 100 * ((int)temperature < 0 ? -1 : 1), usb ? "in" : "out", type, port_volt / 1000,
		    port_current / 1000, limit / 1000);
	}
}

static bool
find_the_link(void)
{
	struct hakios_smem area = { (const volatile uint8_t *)soccp.memory, SOCCP_SMEM_SIZE };
	struct smem_item item[24];
	uint32_t cacheline = 0, size = 0, partition = hakios_smem_partition(&area, HOST_US, HOST_SOCCP, &cacheline, &size);
	uint32_t descriptor_size = 0;
	char line[300];
	unsigned count;
	int n = 0;

	if (partition == 0) {
		say("soccp: no shared memory between us and the SoCCP: left alone\n");
		return false;
	}
	count = hakios_smem_items(&area, partition, cacheline, item, 24);
	line[0] = 0;
	for (unsigned i = 0; i < count && i < 24; i++) {
		n += scnprintf(line + n, sizeof(line) - (size_t)n, " %u(%u)", item[i].item, item[i].size);
		if (item[i].item == ITEM_DESCRIPTOR) {
			soccp.descriptor = item[i].offset;
			descriptor_size = item[i].size;
		} else if (item[i].item == ITEM_OUR_QUEUE) {
			soccp.ours = item[i].offset;
			soccp.ours_size = item[i].size;
		} else if (item[i].item == ITEM_THEIR_QUEUE) {
			soccp.theirs = item[i].offset;
			soccp.theirs_size = item[i].size;
		}
	}
	say("soccp: the shared memory with it: %#x bytes at %#x, %u items:%s\n", size, SOCCP_SMEM + partition, count, line);
	if (descriptor_size < GLINK_DESCRIPTOR_SIZE || (soccp.descriptor & 3) || !glink_queues_usable(soccp.ours_size, soccp.theirs_size)) {
		say("soccp: GLINK's queues are not there: left alone\n");
		return false;
	}
	say("soccp: our queue read to %#x, written to %#x; its queue read to %#x, written to %#x\n", mark(GLINK_OUR_TAIL),
	    mark(GLINK_OUR_HEAD), mark(GLINK_THEIR_TAIL), mark(GLINK_THEIR_HEAD));
	return true;
}

/* the link to the SoCCP made: false when there is none to ask over */
static bool
open_the_link(void)
{
	bool said;

	soccp.features = INTENT_REUSE;
	if (mark(GLINK_OUR_HEAD) >= soccp.ours_size || mark(GLINK_THEIR_TAIL) >= soccp.theirs_size || ((mark(GLINK_OUR_HEAD) |
	    mark(GLINK_THEIR_TAIL)) & 7)) {
		say("soccp: the marks are in no queue: left alone\n");
		return false;
	}
	/* what the boot loader was answered comes first; the version is said by us when it was never said, or nothing came of it */
	said = mark(GLINK_OUR_HEAD) != 0;
	for (unsigned ms = 0; ms < 6000 && !soccp.open && !soccp.broken; ms++) {
		listen();
		if (!soccp.agreed && !soccp.broken && (!said || ms == 200)) {
			said = true;
			tell(GLINK_VERSION, GLINK_VERSION_1, soccp.features, NULL, 0);
		}
		if (ms == 3000 && soccp.agreed && !soccp.asked) {
			open_ours();
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	say("soccp: versions %s, the battery manager's channel %s; %u messages sent, %u heard\n", soccp.agreed ? "agreed" : "NOT AGREED",
	    soccp.open ? "open" : soccp.their_channel ? "opened by it only" : soccp.acked ? "opened by us only" : "NOT OPEN", soccp.sent,
	    soccp.heard);
	return soccp.open && !soccp.broken;
}

/* until the next round: the queue emptied every second (its other messages must not fill it), and the cable looked at: it going in or
 * out is shown at once */
static void
wait_a_round(void)
{
	static uint32_t was;

	for (unsigned s = 0; s < ROUND_SECONDS && !(soccp.broken && tlmm == 0); s++) {
		uint32_t bus = 0;

		delay_for_interval(1000, NSEC_PER_MSEC);
		if (!soccp.open || soccp.broken) {
			(void)charge_second(false, 0);
			continue;
		}
		listen();
		if (soccp.xiaomi) {
			bool answered = mca_read(MCA_BUS_VOLTAGE, &bus);

			if (charge_second(answered, bus)) {
				return;
			}
			if (!answered) {
				continue;
			}
			uint32_t now = bus > 4000000 ? 1 : 2;
			uint32_t bus_current = 0, mv, ma;

			/* (idle_probe=N: the power's figures once a second while a stretch is measured) */
			if (tlmm != 0 && hakios_idle_probe_sampling() && mca_read(MCA_BUS_CURRENT, &bus_current) &&
			    gauge_word(&gauge_bus, GAUGE_VOLTAGE, &mv) && gauge_word(&gauge_bus, GAUGE_CURRENT, &ma) && mv >= 2500 && mv <= 5000) {
				hakios_idle_probe_sample((int32_t)(bus / 1000), (int32_t)(bus_current / 1000), (int32_t)mv, (int16_t)ma);
			}

			if (now != was) {
				bool first = was == 0;

				was = now;
				if (!first) {
					return;
				}
			}
		}
	}
}

static void
soccp_thread(void *parameter, __unused wait_result_t result)
{
	const uint32_t mode = (uint32_t)(uintptr_t)parameter;
	unsigned silent = 0;
	bool link = find_the_link();
	uint32_t value;

	if (mode < 2) {
		return;
	}
	link = link && open_the_link();
	for (int tries = 0; tries < 3 && link && !soccp.xiaomi && !soccp.broken; tries++) {
		soccp.xiaomi = mca_read(MCA_BUS_VOLTAGE, &value) || mca_read(MCA_CHARGE_STATUS, &value);
	}
	if (link && soccp.xiaomi) {
		say("soccp: Xiaomi's charge manager answers\n");
	} else if (link && tlmm == 0) {
		look_at_the_list();
	}
	for (unsigned round = 0; ((link && !soccp.broken) || tlmm != 0) && silent < 5; round++) {
		uint64_t before = spoke_at;

		if (soccp.xiaomi || tlmm != 0) {
			silent = xiaomi_round(round) ? 0 : silent + 1;
		} else {
			battery_round(round);
			silent = spoke_at == before ? silent + 1 : 0;
		}
		if (soccp.broken) {
			soccp.xiaomi = false;
		}
		wait_a_round();
	}
	charge_leave("the readings end");
	if (link || tlmm != 0) {
		say("soccp: %s: it is asked no more, the battery is its voltage's again\n", soccp.broken ? "the link broke" : "no answers");
	}
}

void
hakios_soccp_battery_init(void)
{
	uint32_t mode = 0, gauge = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("soccp", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {       /* (the feature that says the SoC is an SM8850) */
		say("soccp: not an SM8850: nothing done\n");
		return;
	}
	soccp.memory = ml_io_map(SOCCP_SMEM, SOCCP_SMEM_SIZE);
	soccp.ipcc = ml_io_map(SOCCP_IPCC, 0x1000);
	if (soccp.memory == 0 || soccp.ipcc == 0) {
		say("soccp: the shared memory or the doorbells cannot be mapped\n");
		return;
	}
	PE_parse_boot_argn("soccp_warmest", &warmest, sizeof(warmest));
	if (mode >= 2 && PE_parse_boot_argn("gauge", &gauge, sizeof(gauge)) && gauge == 1 && hakios_board()->pins.tlmm != 0) {
		tlmm = ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE);
		if (tlmm != 0 && (rd(GPIO_CFG(GAUGE_PIN_SDA)) & GPIO_EGPIO_PRESENT_BIT)) {
			gauge_cfg_more |= GPIO_EGPIO_ENABLE_BIT;        /* (else the low-power island's side of the pin is driven, tlmm.h) */
		}
	}
	if (tlmm != 0) {
		charge_init();
	}
	if (kernel_thread_start(soccp_thread, (void *)(uintptr_t)mode, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
