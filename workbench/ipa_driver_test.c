/*
 * The IPA's data path for this processor (drivers/board/ipa.c, as popsicle has it: IPA 5.5, GSI 5.0), compiled as it is
 * into a host program, against a model of the GSI: its channels and event rings take the driver's commands, a doorbell
 * makes the model read the transfer elements where the driver put them, move the bytes and write the events. What is
 * tested:
 *   - a gigabyte of downlink and its uplink, more than the 970 MB after which a modem's IPA driver asserted, with the
 *     driver's counters going past 2^32 on the way: every packet once, in order, whole, and never more elements in a ring
 *     than it holds (the model says so);
 *   - which TX instance the receiving endpoints are given, asked for and not;
 *   - an uplink that stops is said, once, and said again when it moves;
 *   - the clean-up after a modem that crashed: in Android's order, the modem's regions and rules gone, the packets stuck in
 *     the uplink out of the way, and packets passing again after it;
 *   - and its giving up, touching nothing more, when the IPA or the GSI does not answer.
 *
 *   ipa_driver_test SCENARIO       one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include <sys/board/ipa.h>

uint64_t gic_unhandled_count;
uint32_t gic_last_unhandled;
uint64_t kvtophys(vm_offset_t va) { return va; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }

static uint8_t sram[0x8000];                    /* the IPA's local memory, from its shared memory's start */
#define SRAM_OFFSET     0x2000u                 /* ... of which ours begins here (mem_offset) */

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	return phys == 0x03f50000u ? (vm_offset_t)sram + SRAM_OFFSET : phys;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "board/ipa.c"
#undef printf

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { if (failures++ < 20) { fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } } while (0)

/* ---- the model ------------------------------------------------------------------------------------------- */

#define IPA_AT          0x03f40000u
#define GSI_AT          0x03e04000u
static uint32_t ipa_registers[0xd000 / 4], gsi_registers[0x40000 / 4];

/* a channel of the model: how far it has read its ring and written its event ring (slots, counted up) */
static struct model {
	uint64_t        taken, filled;          /* TREs carried out; TREs the driver has rung for */
	uint64_t        events, read;           /* events written; events the driver says it has read */
} model[32];
static bool uplink_stuck, commands_dead, generic_dead, stop_dead, drop_frees, rx_immediate;
static uint32_t ch_db_msb_writes, ev_db_msb_writes, rx_ch_db_writes, rx_ev_db_writes;
static bool db_order_violation;
static char order[512];                         /* what the modem's clean-up did, one letter each */
static uint32_t commands_seen;

static void (*uplink)(const uint8_t *frame, uint32_t length);

static void
did(char what)
{
	size_t n = strlen(order);

	if ((n == 0 || order[n - 1] != what) && n + 1 < sizeof(order)) {
		order[n] = what;
	}
}

static uint32_t reg(uint32_t offset) { return gsi_registers[offset / 4]; }
static uint64_t reg64(uint32_t offset) { return reg(offset) | (uint64_t)reg(offset + 4) << 32; }

static struct channel *
driver_channel(unsigned id)
{
	for (unsigned n = 0; n < 4; n++) {
		if (channels[n]->id == id) {
			return channels[n];
		}
	}
	return NULL;
}

/* one TRE of channel `id` is finished: its event written, and the event ring's write pointer moved */
static void
finish(unsigned id, uint64_t tre, uint16_t length)
{
	struct model *m = &model[id];
	unsigned ring = reg(0x14000 + 0x80 * id + 4) >> 24;
	uint32_t slots = (reg(0x1c000 + 0x80 * ring + 4) & 0xffffff) / 16;
	uint64_t base = reg64(0x1c000 + 0x80 * ring + 8);
	struct event e = { .xfer = tre, .len = length, .code = 1, .chid = (uint8_t)id };

	CHECK(m->events - m->read < slots, "channel %u: event %llu written over one the driver has not read (%llu)", id,
	    (unsigned long long)m->events, (unsigned long long)m->read);
	memcpy((void *)(base + (m->events % slots) * 16), &e, sizeof(e));
	m->events++;
	gsi_registers[(0x1c000 + 0x80 * ring + 16) / 4] = (uint32_t)(base + (m->events % slots) * 16);
}

static bool
next_tre(unsigned id, struct tre *t, uint64_t *at)
{
	struct model *m = &model[id];
	uint32_t slots = (reg(0x14000 + 0x80 * id + 4) & 0xffffff) / 16;

	if (m->taken == m->filled) {
		return false;
	}
	*at = reg64(0x14000 + 0x80 * id + 8) + (m->taken % slots) * 16;
	memcpy(t, (const void *)*at, sizeof(*t));
	m->taken++;
	return true;
}

static void
command_carried_out(const struct tre *t)
{
	const uint8_t *payload = (const uint8_t *)t->addr;
	uint64_t w[3];

	memcpy(w, payload, t->len_opcode == 0x13 || t->len_opcode == 9 ? 16 : 24);
	commands_seen++;
	if (t->len_opcode == 0x13) {
		uint32_t size = (w[0] >> 16) & 0xffff, local = (w[0] >> 32) & 0xffff;

		CHECK(local + size <= sizeof(sram) && (w[0] >> 48) == 0, "a copy of %#x bytes to %#x", size, local);
		memcpy(sram + local, (const void *)w[1], size);
		did('z');
	} else if (t->len_opcode == 9) {
		memcpy(sram + ((w[1] >> 12) & 0xffff), (const void *)w[0], w[1] & 0xfff);
		did('t');
	} else {
		memcpy(sram + ((w[1] >> 12) & 0xffff), (const void *)w[0], w[1] & 0xfff);
		memcpy(sram + (w[1] >> 40 & 0xffff), (const void *)w[2], (w[1] >> 28) & 0xfff);
		did('t');
	}
}

static bool down_send(unsigned packets, uint32_t length);

static void
run_ring(unsigned id)
{
	struct tre t;
	uint64_t at;

	if (id == command.id && !commands_dead) {
		while (next_tre(id, &t, &at)) {
			command_carried_out(&t);
			finish(id, at, 0);
		}
	} else if (id == modem_tx.id && !uplink_stuck) {
		while (next_tre(id, &t, &at)) {
			if (uplink != NULL) {
				uplink((const uint8_t *)t.addr, t.len_opcode);
			}
			finish(id, at, t.len_opcode);
		}
	} else if (id == modem_rx.id && rx_immediate) {
		while (down_send(1, 200)) {
		}
	}
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (address >= IPA_AT && address < IPA_AT + sizeof(ipa_registers)) {
		return ipa_registers[(address - IPA_AT) / 4];
	}
	CHECK(address >= GSI_AT + 0xc000 && address < GSI_AT + sizeof(gsi_registers), "a read at %#lx", (unsigned long)address);
	return gsi_registers[(address - GSI_AT) / 4];
}

static void
state_set(uint32_t context, uint32_t state)
{
	gsi_registers[context / 4] = (gsi_registers[context / 4] & ~(0xfu << 20)) | state << 20;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	uint32_t at;

	if (address >= IPA_AT && address < IPA_AT + sizeof(ipa_registers)) {
		at = (uint32_t)(address - IPA_AT);
		ipa_registers[at / 4] = value;
		if (at >= 0x1000 && at < 0x2000 && (at & 0x7f) == 0x2c && (at - 0x1000) / 0x80 >= 18 && (at - 0x1000) / 0x80 <= 22 && value == 1) {
			did('h');
			if (drop_frees && uplink_stuck) {       /* what waited for the modem is dropped: the uplink runs again */
				uplink_stuck = false;
				run_ring(modem_tx.id);
			}
		}
		if (at == 0x404) {
			did('f');
		}
		return;
	}
	at = (uint32_t)(address - GSI_AT);
	CHECK(at >= 0xc000 && at < sizeof(gsi_registers), "a write at %#lx", (unsigned long)address);
	if (at == 0x25008) {                                            /* a command to a channel */
		static const uint8_t to[16] = { [GSI_CH_ALLOCATE] = 1, [GSI_CH_START] = 2, [GSI_CH_STOP] = 3, [GSI_CH_RESET] = 1 };
		unsigned id = value & 0xff, opcode = value >> 24;

		if (opcode == GSI_CH_STOP && stop_dead) {
			return;
		}
		if (opcode == GSI_CH_RESET) {
			model[id].taken = model[id].filled = 0;
			uplink_stuck = false;
			did('r');
		}
		state_set(0x14000 + 0x80 * id, to[opcode]);
		return;
	}
	if (at == 0x25010) {                                            /* ... to an event ring */
		state_set(0x1c000 + 0x80 * (value & 0xff), 1);
		return;
	}
	if (at == 0x25018) {                                            /* ... about another processor's channel */
		unsigned opcode = value & 0x1f, id = (value >> 5) & 0x1f, ee = (value >> 10) & 0xf;

		CHECK(ee == 1 && id <= 8, "a generic command %u for channel %u of EE %u", opcode, id, ee);
		CHECK((reg(0x25400) & 0xe0) == 0, "the last result is cleared first: %#x", reg(0x25400));
		did(opcode == 3 ? '+' : opcode == 4 ? '-' : opcode == 1 ? 'H' : '?');
		if (!generic_dead) {
			static unsigned asked;

			/* (one in five is to be asked again, one does not run) */
			gsi_registers[0x25400 / 4] |= (++asked % 5 == 0 ? 6u : id == 2 ? 2u : 1u) << 5;
		}
		return;
	}
	if (at >= 0x24000 && at < 0x24000 + 8 * 32 && (at & 7) == 4) {  /* a channel doorbell's upper 32 bits */
		ch_db_msb_writes++;
		gsi_registers[at / 4] = value;
		return;
	}
	if (at >= 0x24000 && at < 0x24000 + 8 * 32 && (at & 7) == 0) {  /* a channel's doorbell */
		unsigned id = (at - 0x24000) / 8;
		uint32_t slots = (reg(0x14000 + 0x80 * id + 4) & 0xffffff) / 16, base = reg(0x14000 + 0x80 * id + 8);
		uint32_t slot = (value - base) / 16;
		struct model *m = &model[id];

		if (id == modem_rx.id) {
			rx_ch_db_writes++;
			if (rx_immediate && m->events - m->read >= slots - 1) {
				db_order_violation = true;
			}
		}
		CHECK(slot < slots && (value - base) % 16 == 0, "channel %u: doorbell %#x, the ring at %#x", id, value, base);
		m->filled += (slot + slots - m->filled % slots) % slots;
		CHECK(m->filled - m->taken < slots, "channel %u: %llu elements in a ring of %u", id,
		    (unsigned long long)(m->filled - m->taken), slots);
		run_ring(id);
		return;
	}
	if (at >= 0x24800 && at < 0x24800 + 8 * 32 && (at & 7) == 4) {  /* an event ring doorbell's upper 32 bits */
		ev_db_msb_writes++;
		gsi_registers[at / 4] = value;
		return;
	}
	if (at >= 0x24800 && at < 0x24800 + 8 * 32 && (at & 7) == 0) {  /* an event ring's: the last event read */
		unsigned ring = (at - 0x24800) / 8;
		uint32_t slots = (reg(0x1c000 + 0x80 * ring + 4) & 0xffffff) / 16, base = reg(0x1c000 + 0x80 * ring + 8);

		if (ring == modem_rx.ring_id) {
			rx_ev_db_writes++;
		}
		for (unsigned id = 0; id < 32; id++) {
			struct model *m = &model[id];

			if (driver_channel(id) != NULL && driver_channel(id)->ring_id == ring && driver_channel(id)->started) {
				uint32_t next = ((value - base) / 16 + 1) % slots;

				m->read += (next + slots - m->read % slots) % slots;
				CHECK(m->read <= m->events, "channel %u: read %llu events of %llu", id, (unsigned long long)m->read,
				    (unsigned long long)m->events);
			}
		}
		return;
	}
	if (at >= 0x1c000 && at < 0x1c000 + 0x80 * 32 && (at & 0x7f) == 8) {
		gsi_registers[(at + 8) / 4] = value;                    /* (an event ring's write pointer begins at its base) */
	}
	if ((at >= 0x14000 && at < 0x14000 + 0x80 * 32 && (at & 0x7f) == 0) || (at >= 0x1c000 && at < 0x1c000 + 0x80 * 32 && (at & 0x7f) == 0)) {
		value = (value & ~(0xfu << 20)) | (gsi_registers[at / 4] & (0xfu << 20));       /* (the state is the GSI's) */
	}
	gsi_registers[at / 4] = value;
}

/* ---- the packets ----------------------------------------------------------------------------------------- */

#define MUX             3
static uint32_t down_sent, down_got, up_sent, up_got;
static uint64_t down_bytes;

static void
packet_make(uint8_t *p, uint32_t length, uint32_t number)
{
	memset(p, (int)(number & 0xff), length);
	memcpy(p, &number, 4);
	memcpy(p + length - 4, &number, 4);
}

static bool
packet_is(const uint8_t *p, size_t length, uint32_t number)
{
	return memcmp(p, &number, 4) == 0 && memcmp(p + length - 4, &number, 4) == 0 && p[length / 2] == (uint8_t)number;
}

static void
down_received(uint8_t mux, const uint8_t *packet, size_t length)
{
	CHECK(mux == MUX && packet_is(packet, length, down_got), "downlink packet %u (%zu bytes, mux %u)", down_got, length, mux);
	down_got++;
	down_bytes += length;
}

static void
up_received(const uint8_t *frame, uint32_t length)
{
	CHECK(frame[0] == 0 && frame[1] == MUX && (uint32_t)(frame[2] << 8 | frame[3]) == length - 4 &&
	    packet_is(frame + 4, length - 4, up_got), "uplink packet %u (%u bytes)", up_got, length);
	up_got++;
}

static bool
up_send(uint32_t length)
{
	uint8_t p[1500];

	packet_make(p, length, up_sent);
	if (!hakios_ipa_transmit(MUX, p, length)) {
		return false;
	}
	up_sent++;
	return true;
}

/* one buffer of `packets` downlink packets, as the IPA aggregates them; false: the driver has given it no buffer */
static bool
down_send(unsigned packets, uint32_t length)
{
	struct tre t;
	uint64_t at;
	uint8_t *to;

	if (!next_tre(modem_rx.id, &t, &at)) {
		return false;
	}
	to = (uint8_t *)t.addr;
	for (unsigned i = 0; i < packets; i++) {
		uint32_t pad = (4 - length % 4) % 4, whole = length + pad;

		to[0] = (uint8_t)pad;
		to[1] = MUX;
		to[2] = (uint8_t)(whole >> 8);
		to[3] = (uint8_t)whole;
		packet_make(to + 4, length, down_sent++);
		to += 4 + whole;
	}
	CHECK((uint64_t)to - t.addr <= t.len_opcode, "a buffer of %u bytes", t.len_opcode);
	finish(modem_rx.id, at, (uint16_t)((uint64_t)to - t.addr));
	return true;
}

static void
phone(const char *arguments)
{
	boot_args = arguments;
	fake_delay_divisor = 20;
	gsi_registers[0x25000 / 4] = 1;
	ipa_registers[0x5c / 4] = (SRAM_OFFSET / 8) << 16;
	memset(sram, 0xee, sizeof(sram));
	uplink = up_received;
	CHECK(hakios_ipa_data_setup55() && hakios_ipa_data_ready(), "the data path is set up");
	CHECK(model[modem_rx.id].filled == modem_rx.slots - 1, "%llu buffers posted", (unsigned long long)model[modem_rx.id].filled);
}

/* a few packets each way: whole, in order, all of them */
static void
packets_pass(void)
{
	uint32_t up = up_sent, down = down_got;

	for (unsigned i = 0; i < 200; i++) {
		CHECK(up_send(60 + i), "uplink packet %u is taken", up_sent);
		CHECK(down_send(3, 1000 + i), "a buffer for downlink");
		(void)hakios_ipa_poll(down_received);
	}
	CHECK(up_sent == up + 200 && up_got == up_sent && down_got == down + 600 && down_got == down_sent, "up %u of %u, down %u of %u",
	    up_got, up_sent, down_got, down_sent);
}

/* ---- the scenarios --------------------------------------------------------------------------------------- */

/*
 * 1.1 GB down in frames of eight packets, an acknowledgement up for each packet, bursts of any size between two polls; the
 * counters begin 20000 before 2^32 (a multiple of the rings, as if that many had gone by), and so wrap early on, long
 * before the end, and the 16-bit ones many times over.
 */
static void
gigabyte(void)
{
	const uint32_t before = (uint32_t)-20480;
	uint64_t began = 0;
	uint32_t burst = 1;

	phone("");
	modem_tx.next += before;
	modem_tx.done += before;
	modem_tx.events += before;
	modem_rx.next += before;
	modem_rx.done += before;
	modem_rx.events += before;
	while (down_bytes < 1100ull * 1000 * 1000 && failures == 0) {
		uint32_t got = down_got;

		burst = burst * 1103515245u + 12345u;
		for (unsigned n = 0; n <= (burst >> 16) % 63 && down_send(8, 1340 + (burst >> 8) % 60); n++) {
		}
		(void)hakios_ipa_poll(down_received);
		CHECK(down_got > got, "a poll brings what was sent");
		for (; got != down_got; got++) {
			CHECK(up_send(52), "an acknowledgement is taken");
		}
		if (began == 0 && modem_rx.done < 0x80000000u && modem_tx.done < 0x80000000u) {
			began = down_bytes;             /* (both past 2^32) */
		}
	}
	(void)hakios_ipa_poll(down_received);
	CHECK(began != 0 && began < down_bytes / 2, "both rings' counters went past 2^32 (after %llu bytes)", (unsigned long long)began);
	CHECK(down_got == down_sent && up_got == up_sent && up_sent == down_got, "down %u of %u, up %u of %u", down_got, down_sent,
	    up_got, up_sent);
	CHECK(modem_tx.next == modem_tx.done && modem_rx.next - modem_rx.done == modem_rx.slots - 1, "nothing leaked: %u outstanding, "
	    "%u buffers", modem_tx.next - modem_tx.done, modem_rx.next - modem_rx.done);
	CHECK(modem_tx.errors == 0 && modem_rx.errors == 0 && modem_tx.dropped == 0, "errors %llu/%llu, %llu dropped",
	    (unsigned long long)modem_tx.errors, (unsigned long long)modem_rx.errors, (unsigned long long)modem_tx.dropped);
	fprintf(stderr, "(%llu bytes down in %u packets, %u up) ", (unsigned long long)down_bytes, down_got, up_got);
}

/* the uplink full: the packet is refused, not written over another, and all go on when it moves */
static void
uplink_full(void)
{
	phone("");
	uplink_stuck = true;
	for (unsigned i = 0; i < 63; i++) {
		CHECK(up_send(100), "packet %u fits", i);
	}
	CHECK(!up_send(100) && modem_tx.dropped == 1, "the 64th does not");
	uplink_stuck = false;
	run_ring(modem_tx.id);
	packets_pass();
	CHECK(up_got == 263, "%u packets up", up_got);
}

static uint32_t select_of(unsigned ep) { return ipa_registers[(0x1000 + 0x80 * ep + 0x6c) / 4]; }

static void
tx_instance_left(void)
{
	ipa_registers[(0x1000 + 0x80 * 24 + 0x6c) / 4] = 2;
	phone("");
	CHECK(select_of(24) == 2 && select_of(17) == 0, "left as found: %#x, %#x", select_of(24), select_of(17));
	CHECK(logged("endpoint 24: PROD_CFG 0x2, now 0x2 (TX instance UL; Android: DL)"), "and said");
}

static void
tx_instance_given(void)
{
	ipa_registers[(0x1000 + 0x80 * 17 + 0x6c) / 4] = 3;
	phone("mpss_ipa_txsel=1");
	CHECK(select_of(24) == 1 && select_of(17) == 0, "modem-rx DL, lan-rx UL: %#x, %#x", select_of(24), select_of(17));
	CHECK(select_of(2) == 0 && select_of(14) == 0, "the sending endpoints have no such register: %#x, %#x", select_of(2), select_of(14));
	CHECK(logged("endpoint 24: PROD_CFG 0, now 0x1 (TX instance DL; Android: DL)"), "and said");
	packets_pass();
}

static unsigned
times_logged(const char *text)
{
	unsigned n = 0;

	for (const char *at = log_text; (at = strstr(at, text)) != NULL; at++) {
		n++;
	}
	return n;
}

static void
stall_said(void)
{
	phone("cell=1");
	packets_pass();
	for (unsigned i = 0; i < 30; i++) {
		usleep(50000);
		(void)hakios_ipa_poll(down_received);
	}
	CHECK(times_logged("STALLED") == 0, "a quiet uplink is no stall");
	uplink_stuck = true;
	CHECK(up_send(100) && up_send(100), "two packets that stay");
	for (unsigned i = 0; i < 50; i++) {
		(void)hakios_ipa_poll(down_received);
		if (i < 15) {
			CHECK(times_logged("STALLED") == 0, "not within %u ms", i * 50);
		}
		usleep(50000);
	}
	CHECK(times_logged("modem-tx: STALLED: 2 packets outstanding") == 1, "said once: %u", times_logged("STALLED"));
	CHECK(times_logged("ipa55: stalled: ") == 1 && times_logged("ipa: stalled: modem-rx: next") == 1, "with the rings and the state");
	uplink_stuck = false;
	run_ring(modem_tx.id);
	(void)hakios_ipa_poll(down_received);
	(void)hakios_ipa_poll(down_received);
	CHECK(times_logged("MOVES AGAIN") == 1, "and that it moves");
}

/* the modem's part of the local memory and of the tables, as a modem that ran leaves them */
static void
modem_ran(void)
{
	memset(sram + SRAM_OFFSET + 0x300, 0xa5, 0x4000);
	for (unsigned i = 0; i < 40; i++) {
		CHECK(up_send(500), "uplink packet %u", i);
	}
}

static bool
all_zero(uint32_t from, uint32_t size)
{
	for (uint32_t i = 0; i < size; i++) {
		if (sram[SRAM_OFFSET + from + i] != 0) {
			return false;
		}
	}
	return true;
}

static void
crash_cleaned(void)
{
	uint64_t entry;

	phone("");
	packets_pass();
	uplink_stuck = true;
	drop_frees = true;
	modem_ran();
	order[0] = 0;
	memset(order, 0, sizeof(order));
	uplink = NULL;
	CHECK(hakios_ipa_modem_crashed(), "cleaned up");
	CHECK(strcmp(order, "+htfz-H") == 0, "flow control, drops, tables, flush, regions, flow control off, halt: %s", order);
	CHECK(all_zero(0xcc0, 0xb20) && all_zero(0x2e78, 0xd48), "the modem's regions are zero");
	CHECK(sram[SRAM_OFFSET + 0xcc0 - 1] == 0xa5 && sram[SRAM_OFFSET + 0x2e78 - 1] == 0xa5 && sram[SRAM_OFFSET + 0x2e78 + 0xd48] == 0xa5,
	    "and nothing beside them");
	memcpy(&entry, sram + SRAM_OFFSET + 0x6a8, 8);
	CHECK(entry == table.phys, "the first route entry is the zero rule's again: %#llx", (unsigned long long)entry);
	CHECK(modem_tx.next == modem_tx.done, "%u uplink packets still stuck", modem_tx.next - modem_tx.done);
	CHECK(!hakios_ipa_data_ready() && !up_send(100) && hakios_ipa_poll(down_received) == 0, "nothing passes until the modem is back");
	uplink = up_received;
	up_got = up_sent;
	hakios_ipa_modem_started();
	CHECK(hakios_ipa_data_ready(), "open again");
	packets_pass();
	for (unsigned i = 0; i < 100; i++) {
		packets_pass();
	}
}

/* the packets stay even so: the channel is reset, its ring begins anew */
static void
crash_channel_reset(void)
{
	phone("");
	packets_pass();
	uplink_stuck = true;
	modem_ran();
	uplink = NULL;
	memset(order, 0, sizeof(order));
	CHECK(hakios_ipa_modem_crashed(), "cleaned up");
	CHECK(strcmp(order, "+htfz-Hr") == 0, "the channel reset last: %s", order);
	uplink = up_received;
	up_got = up_sent;
	hakios_ipa_modem_started();
	packets_pass();
}

static void
crash_ipa_stuck(void)
{
	phone("");
	uplink_stuck = commands_dead = true;
	modem_ran();
	memset(order, 0, sizeof(order));
	CHECK(!hakios_ipa_modem_crashed(), "the IPA takes no command: given up");
	CHECK(strcmp(order, "+h") == 0, "and nothing more is asked of it: %s", order);
	CHECK(!hakios_ipa_data_ready() && !up_send(100), "the data path stays stopped");
	CHECK(logged("IT IS STUCK ITSELF"), "and said");
}

static void
crash_gsi_silent(void)
{
	phone("");
	generic_dead = true;
	commands_seen = 0;
	memset(order, 0, sizeof(order));
	CHECK(!hakios_ipa_modem_crashed(), "the GSI does not answer: given up");
	CHECK(strcmp(order, "+") == 0 && commands_seen == 0, "after the first question: %s, %u", order, commands_seen);
	CHECK(!hakios_ipa_data_ready(), "the data path stays stopped");
}

static void
crash_channel_stuck(void)
{
	phone("");
	uplink_stuck = stop_dead = true;
	modem_ran();
	CHECK(!hakios_ipa_modem_crashed(), "the channel does not stop: given up");
	CHECK(!hakios_ipa_data_ready(), "the data path stays stopped");
}

/* never set up (no data path, or another IPA): nothing is touched */
static void
crash_no_data_path(void)
{
	boot_args = "";
	CHECK(!hakios_ipa_modem_crashed(), "nothing to clean up with");
	hakios_ipa_modem_started();
	CHECK(!hakios_ipa_data_ready() && order[0] == 0, "and nothing opened or asked: %s", order);
}

static uint32_t qmap_acks_seen;
static uint8_t qmap_last_cmd, qmap_last_type;

static void
up_received_with_qmap(const uint8_t *frame, uint32_t length)
{
	if (length >= 6 && (frame[0] & 0x80) != 0) {
		qmap_acks_seen++;
		qmap_last_cmd = frame[4];
		qmap_last_type = frame[5] & 3;
		return;
	}
	if (frame[1] == MUX) {
		up_received(frame, length);
	}
}

/* inject one QMAP command (e.g. FLOW_DISABLE=1, FLOW_ENABLE=2) from the modem on `mux` */
static bool
down_send_qmap_cmd(uint8_t mux, uint8_t cmd_name)
{
	struct tre t;
	uint64_t at;
	uint8_t *to;

	if (!next_tre(modem_rx.id, &t, &at)) {
		return false;
	}
	to = (uint8_t *)t.addr;
	to[0] = 0x80;                   /* command bit set, pad 0 */
	to[1] = mux;
	to[2] = 0;
	to[3] = 8;                      /* 8-byte command payload */
	to[4] = cmd_name;
	to[5] = 0;                      /* request (type 0) */
	to[6] = 0;
	to[7] = 0;
	to[8] = 0x11;
	to[9] = 0x22;
	to[10] = 0x33;
	to[11] = 0x44;
	finish(modem_rx.id, at, 12);
	return true;
}

/*
 * ipa_v55_fix=1: saturated downlink where GSI immediately refills the event ring on every RX CH_DOORBELL.
 * EV_DOORBELL must precede CH_DOORBELL (batched every 16 events), 64-bit MSB doorbells must be written,
 * and zero event-ring overflows may occur.
 */
static void
v55_fix_order(void)
{
	phone("ipa_v55_fix=1");
	CHECK(ch_db_msb_writes > 0 && ev_db_msb_writes > 0, "64-bit doorbells written: ch_msb %u ev_msb %u", ch_db_msb_writes,
	    ev_db_msb_writes);
	/* fill the entire RX event ring before polling */
	while (down_send(1, 200)) {
	}
	rx_ch_db_writes = rx_ev_db_writes = 0;
	rx_immediate = true;
	for (unsigned i = 0; i < 4; i++) {
		(void)hakios_ipa_poll(down_received);
	}
	rx_immediate = false;
	(void)hakios_ipa_poll(down_received);
	CHECK(!db_order_violation, "EV_DOORBELL always preceded RX CH_DOORBELL");
	CHECK(rx_ev_db_writes >= rx_ch_db_writes && rx_ch_db_writes > 0, "batched doorbells: ev %u ch %u", rx_ev_db_writes,
	    rx_ch_db_writes);
	CHECK(down_got == down_sent && down_got >= 200, "down %u of %u delivered intact", down_got, down_sent);
}

/*
 * ipa_v55_fix=1: QMAP FLOW_DISABLE pauses uplink TX on the affected mux while still sending the QMAP ACK
 * and allowing other muxes; FLOW_ENABLE resumes TX.
 */
static void
v55_fix_flow(void)
{
	uint8_t other[64] = { 0x45 };

	phone("ipa_v55_fix=1");
	uplink = up_received_with_qmap;
	CHECK(up_send(100), "uplink open before FLOW_DISABLE");
	CHECK(down_send_qmap_cmd(MUX, 1), "inject FLOW_DISABLE");
	(void)hakios_ipa_poll(down_received);
	CHECK(qmap_acks_seen == 1 && qmap_last_cmd == 1 && qmap_last_type == 1, "FLOW_DISABLE ACK sent (%u, cmd %u, type %u)",
	    qmap_acks_seen, qmap_last_cmd, qmap_last_type);
	CHECK(!up_send(100), "mux %u paused while FLOW_DISABLE active", MUX);
	CHECK(qmap_flow.paused_drops == 1, "drop counted (%llu)", (unsigned long long)qmap_flow.paused_drops);
	CHECK(hakios_ipa_transmit(MUX + 1, other, sizeof(other)), "other mux still transmits");
	CHECK(down_send_qmap_cmd(MUX, 2), "inject FLOW_ENABLE");
	(void)hakios_ipa_poll(down_received);
	CHECK(qmap_acks_seen == 2 && qmap_last_cmd == 2 && qmap_last_type == 1, "FLOW_ENABLE ACK sent (%u, cmd %u, type %u)",
	    qmap_acks_seen, qmap_last_cmd, qmap_last_type);
	CHECK(up_send(100), "mux %u resumes after FLOW_ENABLE", MUX);
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "gigabyte", gigabyte },
	{ "uplink_full", uplink_full },
	{ "tx_instance_left", tx_instance_left },
	{ "tx_instance_given", tx_instance_given },
	{ "stall_said", stall_said },
	{ "crash_cleaned", crash_cleaned },
	{ "crash_channel_reset", crash_channel_reset },
	{ "crash_ipa_stuck", crash_ipa_stuck },
	{ "crash_gsi_silent", crash_gsi_silent },
	{ "crash_channel_stuck", crash_channel_stuck },
	{ "crash_no_data_path", crash_no_data_path },
	{ "v55_fix_order", v55_fix_order },
	{ "v55_fix_flow", v55_fix_flow },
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
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
