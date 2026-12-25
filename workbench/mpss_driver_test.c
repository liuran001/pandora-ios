/*
 * The modem's bring-up and its link (drivers/board/mpss.c), compiled as it is into a host program, its parts that
 * need no TrustZone and no running modem called one at a time: against a model of the doorbells (IPCC) and of the
 * shared memory with GLINK's queues in it, the modem's side of them played by the test, and its QMI answers handed
 * to the driver's receivers as the link's thread hands them on. What is tested: the modem's QRTR hello on "IPCRTR"
 * closed and opened again is answered, as the first one was; an intent of the modem's told again is known once, at
 * its new size; a packet too long for our intent is dropped whole -- its last piece is not handed on as a datagram
 * of its own -- and the intent given back; a late answer to an INIT_DRIVER sent before is not taken for the answer
 * to the one sent last; and a request for the modem's files with an empty list of pieces reads nothing past it.
 * (2026-12-22) And the modem's restart after a crash (mpss_restart.h), TrustZone's half and the IPA's stood in for: off
 * unless asked for, its order, what is told as over, what is forgotten, and where it gives up.
 *
 *   mpss_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

/* ---- the SoC's blocks, at the driver's built-in addresses ------------------------------------------------- */

#define IPCC_AT         0x00408000u
#define SMEM_BYTES      0x200000u
static uint32_t ipcc_at = IPCC_AT;              /* (irq_ipcc=1 is the SM8850's: 0x01106000) */

/* IPCC: the doorbells recorded, the one at the front named until it is cleared */
static uint32_t pending[16];
static unsigned pending_count;

static uint8_t *smem_bytes;                     /* the shared memory: the driver reads it as memory and through rd() */

static bool
in_smem(vm_offset_t address)
{
	return smem_bytes != NULL && address >= (vm_offset_t)smem_bytes && address < (vm_offset_t)smem_bytes + SMEM_BYTES;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;

	if (in_smem(address)) {
		memcpy(&value, (const void *)address, 4);
		return value;
	}
	if (address == ipcc_at + 0x10) {                                /* (IPCC_RECEIVED) */
		return pending_count ? pending[0] : 0xffffffffu;
	}
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (in_smem(address)) {
		memcpy((void *)address, &value, 4);
		return;
	}
	if (address == ipcc_at + 0x1c) {                                /* (IPCC_CLEAR): that one heard, the next named */
		for (unsigned i = 0; i < pending_count; i++) {
			if (pending[i] == value) {
				memmove(&pending[i], &pending[i + 1], (pending_count - i - 1) * sizeof(pending[0]));
				pending_count--;
				break;
			}
		}
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
void ml_io_unmap(vm_offset_t address __unused, vm_size_t size __unused) { }

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys __unused, vm_size_t size, unsigned int flags __unused)
{
	return size == SMEM_BYTES ? (vm_offset_t)smem_bytes : 0;
}

uint64_t kvtophys(vm_offset_t va) { return va; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }

/* (what mpss.c calls elsewhere: these scenarios reach none of it, or nothing of it that answers) */
struct fake_lock hakios_aop_mailbox_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smem_alloc_lock = { PTHREAD_MUTEX_INITIALIZER };
struct fake_lock hakios_rsc_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smmu_lock = { PTHREAD_MUTEX_INITIALIZER };
const uint8_t *hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size __unused, int *disk __unused)
{
	return NULL;
}
int hakios_ufs_read_partition(const char *name __unused, uint64_t offset __unused, uint8_t *to __unused, uint64_t size __unused,
    uint64_t *whole __unused) { return ENXIO; }
void hakios_ipa_modem_endpoints(uint32_t *to_modem __unused, uint32_t *from_modem __unused) { }
void hakios_cell_session(bool up __unused, uint32_t ip __unused, uint32_t mask __unused, uint32_t gateway __unused,
    uint32_t dns1 __unused, uint32_t dns2 __unused, uint32_t mtu __unused) { }
bool hakios_ipa_data_setup(void) { return false; }
void hakios_ipa_data_stop(bool leaving __unused) { }
bool hakios_board_has(uint32_t feature __unused) { return true; }
void loader_return(void) { }
void hakios_adsp_voice(bool on);
void hakios_adsp_voice_mute(bool on __unused) { }
void hakios_adsp_voice_sim(unsigned sim __unused) { }
void hakios_adsp_voice_speaker(bool on __unused) { }
bool hakios_ipa_data_ready(void) { return false; }
bool hakios_ipa_transmit(uint8_t mux __unused, const void *packet __unused, size_t length __unused) { return false; }
void hakios_ipa55_watch(const char *when __unused) { }
void hakios_ipa55_crash_rings(void) { }

/* ---- what the modem's restart calls elsewhere: written down in the order it comes, and answered as a scenario wants --- */

static char order[256];                         /* "ipa off on open cell 8 9 10 11 ..." */
static bool ipa_refuses, off_refuses, on_refuses, on_waits, modem_is_off, audio_on = true;
static uint32_t barks;
static void modem_state(uint32_t value);        /* its SMP2P word */

static void
came(const char *what)
{
	strlcat(order, what, sizeof(order));
	strlcat(order, " ", sizeof(order));
}

void hakios_adsp_voice(bool on) { audio_on = on; }
uint32_t hakios_modem_barks(void) { return barks; }
bool hakios_modem_is_off(void) { return modem_is_off; }
bool hakios_ipa_modem_crashed(void) { came("ipa"); return !ipa_refuses; }
void hakios_ipa_modem_started(void) { came("open"); }
void hakios_cell_modem_restarted(void) { came("cell"); }

bool
hakios_modem_power_off(void)
{
	came("off");
	modem_is_off = !off_refuses;
	if (modem_is_off) {
		modem_state(0);
	}
	return modem_is_off;
}

bool
hakios_modem_power_on(void (*listen)(void), const volatile bool *give_up)
{
	came("on");
	listen();
	while (on_waits && !*give_up) {
		usleep(1000);
	}
	modem_is_off = on_refuses || on_waits;
	modem_state(modem_is_off ? 0 : 2 /* READY */);
	return !modem_is_off;
}

static char *
host_strnstr(const char *s, const char *find, size_t slen)
{
	size_t n = strlen(find);

	for (size_t i = 0; n <= slen && i <= slen - n && s[i] != 0; i++) {
		if (strncmp(s + i, find, n) == 0) {
			return (char *)(uintptr_t)(s + i);
		}
	}
	return NULL;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wformat-truncation"
#pragma GCC diagnostic ignored "-Wincompatible-pointer-types"    /* (a string or bytes, whichever is there: clang only warns) */
#define __offsetof offsetof
#define strnstr host_strnstr
#define trunc_page(x)                   ((x) & ~(vm_offset_t)PAGE_MASK)
#define SYSCTL_STRING(parent, nbr, name, access, ptr, len, descr) extern int fake_unused_string_##name
#define VM_WIMG_IO 2

/* (what the settings' sysctls are made of: the fake kernel's; root asks) */
#define oid_name name
#define kauth_cred_issuser(cred) 1

#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/irq_wait.c"
#include "board/ipcc_irq.c"
#include "board/nas.c"
#define get mpss_get
#include "board/mpss.c"
#undef get
#undef printf

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* the phone, with the driver's blocks mapped as the first steps leave them, and no pauses */
static void
phone(void)
{
	boot_args = "";
	fake_delay_divisor = 5;
	need(&ipcc);
	pause_ms = 0;
	new_from = ~0u;
	step = 9;
}

/* ---- the shared memory, laid out as a boot loader does (workbench/smem_test.c) ---------------------------- */

#define TABLE           (SMEM_BYTES - 0x1000u)
#define OURS_WITH_MPSS  0x10000u                /* the partition of processors 0 and 1 */

static void
shared_memory(void)
{
	struct smem_table table = { .magic = "$TOC", .version = 1, .count = 1 };
	struct smem_table_entry entry = { .offset = OURS_WITH_MPSS, .size = 0x40000, .host0 = SMEM_US, .host1 = SMEM_MPSS,
		                          .cacheline = 64 };
	struct smem_partition header = { .magic = "$PRT", .host0 = SMEM_US, .host1 = SMEM_MPSS, .size = 0x40000,
		                         .free_uncached = sizeof(header), .free_cached = 0x40000 };

	smem_bytes = aligned_alloc(4096, SMEM_BYTES);
	memset(smem_bytes, 0, SMEM_BYTES);
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	memcpy(smem_bytes + TABLE + sizeof(table), &entry, sizeof(entry));
	memcpy(smem_bytes + OURS_WITH_MPSS, &header, sizeof(header));
}

/* an item of the partition of us and the modem, `length` bytes, from the bottom; where its bytes are */
static uint32_t
smem_item_made(uint16_t item, uint32_t length)
{
	struct smem_partition header;
	uint32_t padded = (length + 7) & ~7u;
	struct smem_entry entry = { .canary = SMEM_CANARY, .item = item, .size = padded, .padding_data = (uint16_t)(padded - length) };
	uint32_t where;

	memcpy(&header, smem_bytes + OURS_WITH_MPSS, sizeof(header));
	where = OURS_WITH_MPSS + header.free_uncached + sizeof(entry);
	memcpy(smem_bytes + OURS_WITH_MPSS + header.free_uncached, &entry, sizeof(entry));
	header.free_uncached += sizeof(entry) + padded;
	memcpy(smem_bytes + OURS_WITH_MPSS, &header, sizeof(header));
	return where;
}

static uint32_t
smem_u32(uint32_t offset)
{
	uint32_t value;

	memcpy(&value, smem_bytes + offset, 4);
	return value;
}

static void
smem_set_u32(uint32_t offset, uint32_t value)
{
	memcpy(smem_bytes + offset, &value, 4);
}

/* GLINK's descriptor and two queues of 8K, found by the driver as step 8 finds them */
#define QUEUE_BYTES     0x2000u
static uint32_t descriptor_at, ours_at, theirs_at, ours_read;

static void
glink_queues(void)
{
	descriptor_at = smem_item_made(ITEM_GLINK_DESCRIPTOR, 32);
	ours_at = smem_item_made(ITEM_GLINK_OUR_QUEUE, QUEUE_BYTES);
	theirs_at = smem_item_made(ITEM_GLINK_THEIR_QUEUE, QUEUE_BYTES);
	CHECK(glink_find(), "the driver finds GLINK's items");
	ours_read = 0;
}

/* a message of the modem's into its queue, padded to eight, and its head moved (under the link's lock: a sender pumps) */
static void
modem_says(uint16_t command, uint16_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { command, param1, param2 };
	uint32_t head, length = sizeof(message) + more_length, padded = (length + 7) & ~7u;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_THEIR_HEAD);
	for (uint32_t i = 0; i < padded; i++) {
		smem_bytes[theirs_at + (head + i) % QUEUE_BYTES] = i < sizeof(message) ? ((const uint8_t *)&message)[i] :
		    i < length ? ((const uint8_t *)more)[i - sizeof(message)] : 0;
	}
	smem_set_u32(descriptor_at + GLINK_THEIR_HEAD, (head + padded) % QUEUE_BYTES);
	lck_mtx_unlock(&glink_lock);
}

static void
modem_opens(uint16_t channel, const char *name, uint32_t name_length)
{
	char padded[64] = { 0 };

	memcpy(padded, name, name_length);
	modem_says(GLINK_OPEN, channel, name_length, padded, (name_length + 7) & ~7u);
}

/* a piece of a packet of the modem's on its channel into our intent: `length` bytes, `left` still to come after it */
static void
modem_sends(uint16_t command, uint16_t channel, uint32_t intent, const void *data, uint32_t length, uint32_t left)
{
	static uint8_t more[0x1000];
	uint32_t words[2] = { length, left };

	memset(more, 0, sizeof(more));
	memcpy(more, words, sizeof(words));
	if (data != NULL) {
		memcpy(more + 8, data, length);
	}
	modem_says((uint16_t)command, channel, intent, more, 8 + length);
}

/* what the driver makes of it all */
static void
pump(void)
{
	lck_mtx_lock(&glink_lock);
	glink_pump();
	lck_mtx_unlock(&glink_lock);
}

/* our messages the modem has not read yet, read now: how many of each command, and the last of each */
static struct glink_message last_of[16];

static void
modem_reads(unsigned counts[16])
{
	uint32_t head;

	memset(counts, 0, 16 * sizeof(counts[0]));
	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 }, length = sizeof(message);

		for (uint32_t i = 0; i < sizeof(message); i++) {
			((uint8_t *)&message)[i] = smem_bytes[ours_at + (ours_read + i) % QUEUE_BYTES];
		}
		if (message.command == GLINK_DATA) {
			for (uint32_t i = 0; i < sizeof(words); i++) {
				((uint8_t *)words)[i] = smem_bytes[ours_at + (ours_read + 8 + i) % QUEUE_BYTES];
			}
			length = 16 + words[0];
		} else if (message.command == GLINK_OPEN) {
			length += message.param2;
		} else if (message.command == GLINK_INTENT) {
			length += 8 * message.param2;
		}
		counts[message.command & 15]++;
		last_of[message.command & 15] = message;
		ours_read = (ours_read + ((length + 7) & ~7u)) % QUEUE_BYTES;
	}
	smem_set_u32(descriptor_at + GLINK_OUR_TAIL, ours_read);
	lck_mtx_unlock(&glink_lock);
}

/* the link as step 9 takes it up, without its thread */
static void
link_taken_up(void)
{
	glink.features = GLINK_INTENT_REUSE;
	glink.up = true;
}

/* "IPCRTR" opened both ways: the modem's open (as its number `theirs') and its acknowledgement of ours */
static void
channel_opened(uint16_t theirs)
{
	unsigned counts[16];

	modem_opens(theirs, glink.channel[CHANNEL_QRTR].name, (uint32_t)strlen(glink.channel[CHANNEL_QRTR].name) + 1);
	pump();
	modem_says(GLINK_OPEN_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	pump();
	modem_reads(counts);
	CHECK(glink.channel[CHANNEL_QRTR].open, "\"IPCRTR\" is open");
}

/* ---- scenarios -------------------------------------------------------------------------------------- */

/* the modem's QRTR hello, from its node's control port to ours, on its channel `theirs' into our first intent */
static void
modem_hello(uint16_t theirs)
{
	struct {
		struct qrtr_header header;
		struct qrtr_control control;
	} hello = { { 1, QRTR_HELLO, 0, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL }, { QRTR_HELLO } };

	modem_sends(GLINK_DATA, theirs, 1, &hello, sizeof(hello), 0);
}

/*
 * The modem closes "IPCRTR" and opens it again -- the driver takes it up afresh, our open and our intents again --
 * and its router, on a channel new to it, says hello again, as it did on the first: that hello is answered as the
 * first was. Left unanswered, the modem's router never takes us for a node that is there: it tells of no service,
 * and finds none of ours (RMTFS, TFTP: what it waits for before it offers anything).
 */
static void
qrtr_hello_again(void)
{
	uint32_t intent[2] = { 0x800, 9 };
	unsigned counts[16] = { 0 }, answered = 0;
	thread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	for (uint16_t session = 0; session < 2; session++) {
		uint16_t theirs = (uint16_t)(5 + session);

		channel_opened(theirs);
		modem_says(GLINK_INTENT, theirs, 1, intent, sizeof(intent));
		modem_hello(theirs);
		for (unsigned waited = 0; counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
			usleep(5000);
			modem_reads(counts);
		}
		CHECK(counts[GLINK_DATA] == 1, "session %u: the modem's hello answered: %u data", session, counts[GLINK_DATA]);
		answered += counts[GLINK_DATA];
		counts[GLINK_DATA] = 0;
		modem_says(GLINK_CLOSE, theirs, 0, NULL, 0);
		WAIT_FOR(!glink.channel[CHANNEL_QRTR].open, 1000);
		modem_reads(counts);
		CHECK(counts[GLINK_CLOSE] == 1, "session %u: closed from our side too", session);
		modem_says(GLINK_CLOSE_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	}
	CHECK(answered == 2, "both hellos answered: %u", answered);
	CHECK(qrtr_hellos == 2, "two hellos heard: %u", qrtr_hellos);
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/* ---- irq_ipcc=1: the modem's rings as an interrupt ---- */

static void (*ipcc_handler)(void *context, uint32_t intid);
static bool rings_lost;

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context __unused)
{
	CHECK(intid == 278 && !edge, "%u", intid);
	ipcc_handler = handler;
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid __unused) { ipcc_handler = NULL; }
void gic_v3_spi_route_boot(uint32_t intid __unused) { }

static void
modem_rings(void)
{
	if (ipcc_handler != NULL && !rings_lost) {
		pending[pending_count++] = IPCC_MPSS << 16 | IPCC_GLINK;
		ipcc_handler(NULL, 278);
		CHECK(pending_count == 0, "heard and cleared");
	}
}

/* the modem's hello answered `times' times over, the channel closed and opened between; how long the slowest answer took, in ms */
static uint32_t
hellos_answered(unsigned times)
{
	uint32_t intent[2] = { 0x800, 9 }, slowest = 0;
	unsigned counts[16] = { 0 };

	for (uint16_t session = 0; session < times; session++) {
		uint16_t theirs = (uint16_t)(5 + session);
		uint64_t began;

		channel_opened(theirs);
		modem_says(GLINK_INTENT, theirs, 1, intent, sizeof(intent));
		modem_rings();
		usleep(20000);                  /* (asleep again) */
		began = mach_absolute_time();
		modem_hello(theirs);
		modem_rings();
		for (counts[GLINK_DATA] = 0; counts[GLINK_DATA] == 0 && irq_ms_since(began) < 5000;) {
			usleep(1000);
			modem_reads(counts);
		}
		CHECK(counts[GLINK_DATA] == 1, "session %u: answered: %u data", session, counts[GLINK_DATA]);
		slowest = MAX(slowest, irq_ms_since(began));
		modem_says(GLINK_CLOSE, theirs, 0, NULL, 0);
		modem_rings();
		WAIT_FOR(!glink.channel[CHANNEL_QRTR].open, 5000);
		modem_reads(counts);
		modem_says(GLINK_CLOSE_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	}
	return slowest;
}

static void
link_by_interrupt(const char *arguments)
{
	thread_t thread;

	phone();
	boot_args = arguments;
	ipcc.phys = ipcc.base = ipcc_at = 0x01106000;
	shared_memory();
	glink_queues();
	link_taken_up();
	CHECK(hakios_ipcc_listen(&link_ring), "listened for");
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
}

/* the link's thread woken by the rings alone: everything is answered long before the slow look, and between it sleeps */
static void
irq_link(void)
{
	uint32_t slowest, wakes, bells;

	link_by_interrupt("irq_ipcc=1 irq_slow_ms=1000");
	slowest = hellos_answered(3);
	CHECK(slowest < 500, "by the ring, not by the slow look: %u ms", slowest);
	CHECK(link_ring.irq.n.by_poll == 0, "no short looks: %u", link_ring.irq.n.by_poll);
	usleep(20000);
	wakes = link_ring.irq.turn;
	usleep(200000);
	CHECK(link_ring.irq.turn == wakes && link_ring.irq.n.by_slow <= 1, "asleep on a still link: %u", link_ring.irq.n.by_slow);
	bells = doorbell.glink;
	CHECK(bells == link_ring.rung[IPCC_GLINK] && bells >= 6, "the link's count of the doorbells goes on: %u", bells);
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/* what found no room in our queue goes out once there is some, though the modem rings for nothing */
static void
irq_link_no_room(void)
{
	unsigned counts[16] = { 0 };

	link_by_interrupt("irq_ipcc=1 irq_slow_ms=1000");
	usleep(20000);
	lck_mtx_lock(&glink_lock);
	while (glink.pending_count == 0) {
		glink_say(15, 1, 0, NULL, 0);
	}
	lck_mtx_unlock(&glink_lock);
	modem_reads(counts);
	WAIT_FOR(glink.pending_count == 0, 400);
	CHECK(glink.pending_count == 0, "sent as soon as there was room");
	link_stop();
}

/* the interrupt is dead: all is answered all the same, and after three slow looks the thread looks as it did before */
static void
irq_link_dead(void)
{
	link_by_interrupt("irq_ipcc=1 irq_slow_ms=30");
	rings_lost = true;
	(void)hellos_answered(3);
	CHECK(!hakios_irq_live(&link_ring.irq) && link_ring.irq.n.misses >= 3, "fell back: %u missed", link_ring.irq.n.misses);
	CHECK(hellos_answered(1) < 500, "and answers as before");
	CHECK(link_ring.irq.n.by_poll != 0, "by looking");
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/* a message sent on "IPCRTR" on a thread of its own, as the QMI clients send from the steps' thread */
static struct {
	uint32_t length;
	int error;
	volatile bool done;
} sending;

static void *
send_thread(void *parameter __unused)
{
	static uint8_t data[0x800];

	sending.error = glink_send(&glink.channel[CHANNEL_QRTR], data, sending.length);
	__atomic_store_n(&sending.done, true, __ATOMIC_RELEASE);
	return NULL;
}

/*
 * The modem tells of an intent of its again, under the number of one we know (its size now another): the one we
 * know is that intent, told anew, not a second beside it -- even when a place before it is free, the modem having
 * taken back another intent. Kept twice, the old size stays, and a message too long for the intent as it is now
 * goes into it: the modem drops it.
 */
static void
intent_told_again(void)
{
	uint32_t two[4] = { 0x100, 5, 0x1000, 6 }, again[2] = { 0x80, 6 };
	unsigned counts[16] = { 0 }, known = 0;
	pthread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	modem_says(GLINK_INTENT, 4, 2, two, sizeof(two));
	modem_says(GLINK_DONE, 4, 5, NULL, 0);                                 /* (its intent 5 taken back) */
	modem_says(GLINK_INTENT, 4, 1, again, sizeof(again));                  /* (its intent 6, of 0x80 bytes now) */
	pump();
	for (unsigned n = 0; n < sizeof(glink.channel[CHANNEL_QRTR].their_intents) / sizeof(glink.channel[CHANNEL_QRTR].their_intents[0]);
	    n++) {
		known += glink.channel[CHANNEL_QRTR].their_intents[n].there;
	}
	CHECK(known == 1, "one intent of the modem's known: %u", known);

	sending.length = 0x200;
	sending.done = false;
	pthread_create(&thread, NULL, send_thread, NULL);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		modem_reads(counts);
	}
	CHECK(counts[GLINK_DATA] == 0, "nothing sent into intent %u, of 0x80 bytes now", last_of[GLINK_DATA].param2);
	CHECK(counts[GLINK_INTENT_REQUEST] == 1, "an intent asked for instead");
	modem_says(GLINK_INTENT_REQUEST_ACK, 4, 0, NULL, 0);
	pthread_join(thread, NULL);
	CHECK(sending.error == ENOBUFS, "and not sent when the modem refuses it: %d", sending.error);
}

/*
 * A packet of the modem's longer than the intent it is sent into (0x800 bytes: our first): the whole of it is
 * dropped -- its first piece, too long, and the last, which would fit, with it: the last is not a datagram of its
 * own, handed on to QRTR as if it were one -- and the intent is given back at its end, as it is after a packet that
 * fits. A packet of one piece too long is given back as well: an intent the modem is never given back is one it
 * never sends into again.
 */
static void
data_too_long(void)
{
	static uint8_t bytes[0xa00];
	unsigned counts[16] = { 0 };

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(6);
	CHECK(glink.channel[CHANNEL_QRTR].our_intent_count > 1 && glink.channel[CHANNEL_QRTR].our_intents[0].size == 0x800,
	    "our first intent is of 0x800 bytes: %#x", glink.channel[CHANNEL_QRTR].our_intents[0].size);
	modem_reads(counts);

	memset(bytes, 0x5a, sizeof(bytes));
	modem_sends(GLINK_DATA, 6, 1, bytes, 0x900, 0x100);                    /* (0x900 into 0x800, 0x100 to come) */
	modem_sends(GLINK_DATA_MORE, 6, 1, bytes, 0x100, 0);
	pump();
	CHECK(glink.channel[CHANNEL_QRTR].first == NULL, "nothing of it handed on: a packet of %u bytes",
	    glink.channel[CHANNEL_QRTR].first != NULL ? glink.channel[CHANNEL_QRTR].first->length : 0);
	modem_reads(counts);
	CHECK(counts[GLINK_DONE_REUSE] == 1 && last_of[GLINK_DONE_REUSE].param2 == 1, "the intent given back once: %u",
	    counts[GLINK_DONE_REUSE]);

	modem_sends(GLINK_DATA, 6, 1, bytes, 0x900, 0);                        /* (0x900 into 0x800, in one piece) */
	pump();
	modem_reads(counts);
	CHECK(glink.channel[CHANNEL_QRTR].first == NULL, "nothing of it handed on");
	CHECK(counts[GLINK_DONE_REUSE] == 1 && last_of[GLINK_DONE_REUSE].param2 == 1, "the intent given back: %u",
	    counts[GLINK_DONE_REUSE]);

	modem_sends(GLINK_DATA, 6, 1, bytes, 0x40, 0);                         /* (and a packet that fits, after them) */
	pump();
	CHECK(glink.channel[CHANNEL_QRTR].first != NULL && glink.channel[CHANNEL_QRTR].first->length == 0x40,
	    "a packet that fits is handed on whole, the intent empty before it");
}

/* an answer of the modem's IPA service to INIT_DRIVER, of transaction `transaction`: accepted, or refused */
static void
ipa_answer(uint16_t transaction, bool accepted)
{
	uint8_t answer[14] = { QMI_RESPONSE, (uint8_t)transaction, (uint8_t)(transaction >> 8), IPA_QMI_INIT_DRIVER, 0, 7, 0,
			       2, 4, 0, accepted ? 0 : 1, 0, accepted ? 0 : 3, 0 };

	ipa_client_receive(NULL, 0, 0x30, answer, sizeof(answer));
}

/*
 * The modem's IPA service comes and is asked to initialize its driver (INIT_DRIVER); it goes and comes back, and is
 * asked again. The answer to the first, accepting it, comes late, after the second was sent: it is not the answer to
 * the second, which the modem has not given yet -- the modem is not told that the IPA is all set up on it (the
 * indication INIT_COMPLETE) before its driver has taken the layout it was sent last.
 */
static void
ipa_late_answer(void)
{
	uint16_t first;

	static const uint8_t registration[7] = { QMI_REQUEST, 9, 0, IPA_QMI_INDICATION_REGISTER, 0, 0, 0 };

	phone();
	CHECK(ipa_qmi_start(), "the IPA's two ports");
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	first = ipa_transaction;
	ipa_client_server(NULL, false, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	CHECK(ipa_transaction != first, "the second INIT_DRIVER is another transaction");
	ipa_host_receive(NULL, 0, 0x31, registration, sizeof(registration));
	CHECK(ipa_indication_wanted, "the modem registers for the indication");
	ipa_answer(first, true);
	CHECK(!ipa_driver_ready && !ipa_indication_sent, "the first's answer is not the second's");
	ipa_answer(ipa_transaction, true);
	CHECK(ipa_driver_ready && ipa_indication_sent, "the second's answer is taken, and the modem told");

	/* a service that is told of again while it is there is asked again: its answer, not the last one's, decides */
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	CHECK(!ipa_driver_ready, "asked again: nothing of the last answer kept");
	ipa_answer(ipa_transaction, false);
	CHECK(!ipa_driver_ready, "the refusal of the one asked last is what counts");
	ipa_qmi_stop();
}

/*
 * The modem's request to read or write its files with the list of pieces empty (a count of 0, the TLV one byte), the
 * TLV at the end of the datagram: with modem_rmtfs_delay=1 the first request is said aloud before it is served, and
 * what is said of it comes from the first piece -- of which there is none, its bytes past the datagram. Nothing is
 * read past it (the sanitizers would say so), and the request is answered as any other.
 */
static void
rmtfs_no_pieces(void)
{
	static const uint8_t request[] = {
		QMI_REQUEST, 1, 0, RMTFS_RW_IOVEC, 0, 15, 0,
		1, 4, 0, 1, 0, 0, 0,                    /* the caller: file 1 */
		2, 1, 0, 0,                             /* a read */
		3, 1, 0, 0,                             /* no pieces */
	};
	static uint8_t file[4096], window[4096];
	uint8_t *datagram = malloc(sizeof(request));    /* (exactly as long as it is: what is past it, the sanitizers know) */

	phone();
	boot_args = "modem_rmtfs_delay=1";
	rmtfs_files[0].data = file;
	rmtfs_files[0].size = sizeof(file);
	rmtfs_files[0].open = true;
	rmtfs_window = window;
	memcpy(datagram, request, sizeof(request));
	rmtfs_receive(NULL, 0, 0x40, datagram, sizeof(request));
	CHECK(rmtfs_reads == 1, "a read of no pieces, served: %u", rmtfs_reads);
	free(datagram);
}

/* ---- the modem started again after a crash (mpss_restart.h) ------------------------------------------------ */

#define FATAL_WORDS     "IPA Assert"

static uint32_t words_at, our_words_at;         /* its SMP2P item and ours */
static unsigned dies_again;                     /* the modem dies this many times more while step 11 runs */

static void
smp2p_made(uint32_t at, const char *entry, uint32_t value)
{
	struct smp2p words = { .magic = SMP2P_MAGIC, .version = SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION, .total = 16, .valid = 1 };

	strncpy(words.entry[0].name, entry, sizeof(words.entry[0].name));
	words.entry[0].value = value;
	memcpy(smem_bytes + at, &words, sizeof(words));
}

static void
modem_state(uint32_t value)
{
	smem_set_u32(words_at + (uint32_t)offsetof(struct smp2p, entry[0].value), value);
}

static bool
step_said(void)
{
	static const char *const names[] = { "8", "9", "10", "11" };

	came(names[step - 8]);
	if (step == 9) {
		/* (the link's thread, as the real step starts it) */
		thread_t thread;

		CHECK(!link_runs, "one link's thread at a time");
		CHECK(!glink.stopping, "senders are let through again");
		modem_state(DSP_READY);
		link_taken_up();
		link_wanted = link_runs = true;
		return kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS;
	}
	if (step == 11 && dies_again != 0) {
		dies_again--;
		modem_state(DSP_READY | DSP_FATAL);
		WAIT_FOR(modem_dead, 5000);
	}
	return true;
}

static bool (*const steps_said[STEPS])(void) = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, step_said, step_said, step_said, step_said,
};

/* A modem that is up, with a call on each SIM, a text under way, mobile data on SIM 2, and services known. */
static void
modem_up(const char *arguments)
{
	uint32_t reason;
	thread_t thread;

	phone();
	boot_args = arguments;
	shared_memory();
	words_at = smem_item_made(ITEM_SMP2P_THEIRS, sizeof(struct smp2p));
	our_words_at = smem_item_made(ITEM_SMP2P_OURS, sizeof(struct smp2p));
	reason = smem_item_made(ITEM_CRASH_REASON, 128);
	strcpy((char *)smem_bytes + reason, FATAL_WORDS);
	smp2p_made(words_at, "slave-kernel", DSP_READY);
	smp2p_made(our_words_at, OUR_ENTRY_STOP, 0);
	glink_queues();
	modem_restart_steps = steps_said;
	modem_restart_arguments();
	dsp_started = true;
	step = 9;
	CHECK(rmtfs_start(), "our services");
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	dms_port = qrtr_open(dms_receive, dms_server, NULL);
	qrtr_lookup(dms_port, QMI_DMS, 0, 0);
	CHECK(hakios_nas_client_open(&nas, &qrtr_ops, nas_changed, NULL) == 0, "NAS");
	nas_opened = true;
	wds_open();
	wms_open();
	line_open();
	call_probe_open();
	gnss_open();
	qrtr_servers[0].service = QMI_DMS;
	qrtr_servers[0].instance = 1;
	qrtr_servers[0].node = 0;
	qrtr_servers[0].port = 0x21;
	qrtr_servers[0].there = true;
	dms_port_number = 0x21;
	voice_calls[0][1] = (struct voice_call){ 3, 2, 1, 4 };
	voice_calls[1][2] = (struct voice_call){ 3, 2, 2, 4 };
	voice_audio_on[1] = calling_on[1] = true;
	sms_out[3].used = true;
	wds_handle = 0x1234;
	wds_up = true;
	cellular_data = 1;
	cellular_up = cellular_registered = cellular2_registered = 1;  /* (as step 11 leaves them) */
	cellular_bars = cellular2_bars = 4;
	voice_ims_registered = voice_ims2_registered = true;
	data_line_now = 1;
	loc_started = true;
	dms2_step = 2;
	nas_start();
	modem_restart_attached();
	usleep(50000);
}

static void
modem_dies(void)
{
	modem_state(DSP_READY | DSP_FATAL);
	WAIT_FOR(modem_dead, 5000);
	CHECK(modem_dead, "the crash is seen");
	/* (modem_dead is set a moment before the restart begins: "none runs" is no end until it has begun, or was refused) */
	WAIT_FOR(modem_restart_limit == 0 || restart_runs || modem_restarts != 0 || logged("NOT DONE"), 5000);
}

/* how many ports of ours are open: none may be lost over a restart */
static unsigned
ports_open(void)
{
	unsigned n = 0;

	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		n += qrtr_ports[p].number != 0;
	}
	return n;
}

/* Without the boot-arg: as before. Said once, no service, nothing touched. */
static void
crash_stays(void)
{
	modem_up("dual_sim=1 ims=1 modem_again=1");
	modem_dies();
	WAIT_FOR(cellular_no_service, 5000);
	usleep(200000);
	CHECK(order[0] == 0 && !restart_runs && modem_restarts == 0, "no restart: \"%s\"", order);
	CHECK(!hakios_modem_crash_handled(), "a watchdog's bark is not left to a restart that does not come");
	CHECK(cellular_no_service == 1 && cellular_registered == 0 && cellular_data == 0, "iOS sees no service");
	CHECK(logged("\"" FATAL_WORDS "\"") && logged("no service until the next boot"), "said");
	CHECK(modem_restart_over(), "nothing to wait for");
	nas_stop();
}

/* A real crash without modem_again=1: no DSP is started after a stop it did not acknowledge. */
static void
crash_refused(void)
{
	modem_up("dual_sim=1 ims=1 modem_restart=2");
	modem_dies();
	WAIT_FOR(cellular_no_service, 5000);
	usleep(200000);
	CHECK(order[0] == 0 && !restart_runs && modem_restarts == 0, "no restart: \"%s\"", order);
	CHECK(logged("NOT DONE: the modem did not stop by its word"), "and why");
	CHECK(cellular_no_service == 1, "no service");
	nas_stop();
}

/* What must be as at a boot after the restart, and that the calls and the text were told as over. */
static void
as_after_a_boot(void)
{
	CHECK(voice_head == 2 && strcmp(voice_lines[0], "C 1 9 1 2 4 -\n") == 0 && strcmp(voice_lines[1], "C 102 9 2 2 4 -\n") == 0,
	    "both calls told ended: %u lines, \"%s\" \"%s\"", voice_head, voice_lines[0], voice_lines[1]);
	CHECK(!audio_on && !calling_on[0] && !calling_on[1], "no call's audio goes on");
	CHECK(!sms_out[3].used && sms_send_failed == 1, "the text failed: %u", sms_send_failed);
	CHECK(dms_port_number == 0 && dms2_step == 0 && !loc_started && !voice_ims_registered && !voice_ims2_registered,
	    "nothing of the last modem's known");
	CHECK(data_line_now == 0 && wds_handle == 0 && !wds_up && cellular_data == 0, "mobile data as at boot");
}

/* The whole of it, in order, and once: the next crash finds the limit reached. */
static void
crash_restarted(void)
{
	modem_up("dual_sim=1 ims=1 modem_restart=1 modem_again=1");
	CHECK(hakios_modem_crash_handled(), "a watchdog's bark is ours to hear");
	/* (its flags say it has restarted by the time it is listened to again: answered in ours) */
	smem_set_u32(words_at + (uint32_t)offsetof(struct smp2p, flags), SMP2P_RESTART_DONE);
	modem_dies();
	CHECK(restart_runs || modem_restarts == 1, "begun");
	WAIT_FOR(!restart_runs, 20000);
	CHECK(strcmp(order, "ipa off on open cell 8 9 10 11 ") == 0, "in order: \"%s\"", order);
	CHECK(!modem_dead && cellular_no_service == 0 && cellular_up == 1 && nas_runs, "service comes back");
	CHECK(modem_restarts == 1 && logged("crash restart: DONE"), "said");
	CHECK(logged("it is started again"), "the crash's line says so");
	CHECK(smem_u32(our_words_at + (uint32_t)offsetof(struct smp2p, flags)) & SMP2P_RESTART_ACK, "its SMP2P restart acknowledged");
	as_after_a_boot();
	/* (the steps of this test open none: what is left is a port that was forgotten) */
	CHECK(ports_open() == 0, "every port closed: %u open", ports_open());

	modem_dies();
	WAIT_FOR(cellular_no_service, 5000);
	usleep(100000);
	CHECK(modem_restarts == 1 && !restart_runs && logged("NOT DONE: 1 restarts in this run already"), "the limit");
	CHECK(cellular_no_service == 1, "no service");
	nas_stop();
}

/* It dies again before it is up, every time: as often as allowed, never more than three times, then no service. */
static void
crash_again_and_again(void)
{
	modem_up("dual_sim=1 ims=1 modem_restart=9 modem_again=1");
	dies_again = 100;
	modem_dies();
	WAIT_FOR(!restart_runs, 60000);
	CHECK(modem_restarts == 3, "three restarts: %u", modem_restarts);
	WAIT_FOR(cellular_no_service, 5000);
	CHECK(cellular_no_service == 1 && modem_dead, "then no service");
	CHECK(strcmp(order, "ipa off on open cell 8 9 10 11 ipa off on open cell 8 9 10 11 ipa off on open cell 8 9 10 11 ") == 0,
	    "in order: \"%s\"", order);
	nas_stop();
}

/* Whatever does not go as it should ends it there: the step after it is not taken. */
static void
gives_up(const char *expected, const char *why, bool off)
{
	modem_up("dual_sim=1 ims=1 modem_restart=3 modem_again=1");
	modem_dies();
	WAIT_FOR(!restart_runs, 20000);
	CHECK(strcmp(order, expected) == 0, "in order: \"%s\"", order);
	CHECK(logged("GIVEN UP") && logged(why), "and why");
	CHECK(modem_restarts == 1 && modem_dead && cellular_no_service == 1 && !nas_runs, "no service, and nothing tries again");
	CHECK(dsp_started == !off, "the run's end shuts it down unless it is surely off");
	CHECK(modem_restart_over(), "nothing to wait for");
}

static void give_up_ipa(void) { ipa_refuses = true; gives_up("ipa ", "the IPA is not to be cleaned up", false); }
static void give_up_off(void) { off_refuses = true; gives_up("ipa off ", "its memory is still its own", false); }
static void give_up_on(void) { on_refuses = true; gives_up("ipa off on ", "the modem did not start", true); }

/* The run ends while the modem starts: the start is cut short, and nothing begins after it. */
static void
run_ends_meanwhile(void)
{
	modem_up("dual_sim=1 ims=1 modem_restart=3 modem_again=1");
	on_waits = true;
	modem_dies();
	WAIT_FOR(strstr(order, "on ") != NULL, 20000);
	CHECK(modem_restart_over(), "the restart ends");
	CHECK(strcmp(order, "ipa off on ") == 0, "and goes no further: \"%s\"", order);
	modem_restart_begin("another", true);
	CHECK(!restart_runs, "none begins any more");
}

/* The modem's side of the stop: acknowledged once asked. */
static void *
stop_thread(void *parameter __unused)
{
	uint32_t value = our_words_at + (uint32_t)offsetof(struct smp2p, entry[0].value);

	for (unsigned waited = 0; waited < 10000 && !(smem_u32(value) & DSP_STOP); waited++) {
		usleep(1000);
	}
	modem_state(DSP_READY | DSP_STOP_ACK);
	return NULL;
}

/* modem_restart_test=S: stopped by its word, which needs no modem_again=1. */
static void
crash_test_asked(void)
{
	pthread_t thread;

	modem_up("dual_sim=1 ims=1 modem_restart=1 modem_restart_test=1");
	pthread_create(&thread, NULL, stop_thread, NULL);
	WAIT_FOR(modem_restarts != 0, 20000);
	pthread_join(thread, NULL);
	WAIT_FOR(!restart_runs, 20000);
	CHECK(strcmp(order, "ipa off on open cell 8 9 10 11 ") == 0, "in order: \"%s\"", order);
	CHECK(!modem_dead && logged("crash restart: DONE"), "back");
	as_after_a_boot();
	nas_stop();
}

/* ... and a modem that does not acknowledge the stop is left alone. */
static void
crash_test_unheard(void)
{
	modem_up("dual_sim=1 ims=1 modem_restart=1 modem_restart_test=1");
	WAIT_FOR(logged("did not acknowledge the stop"), 30000);
	CHECK(logged("crash test: NOT DONE"), "said");
	CHECK(order[0] == 0 && !modem_dead && modem_restarts == 0, "and nothing done: \"%s\"", order);
	nas_stop();
}

/* In airplane mode at the crash: the next modem is left in low power, and taken for being in it. */
static void
crash_in_airplane_mode(void)
{
	modem_up("dual_sim=1 ims=1 modem_restart=1 modem_again=1");
	cellular_mode = MODE_AIRPLANE;
	modem_dies();
	WAIT_FOR(!restart_runs, 20000);
	CHECK(logged("crash restart: DONE"), "back");
	CHECK(cellular_mode_applied == MODE_AIRPLANE && !data_restart, "it is in low power as it came up, and stays so");
	nas_stop();
}

/* Its watchdog barks and it says nothing (mpss_wdog=1): taken for crashed. */
static void
crash_watchdog(void)
{
	modem_up("dual_sim=1 ims=1 modem_restart=1 modem_again=1");
	barks = 1;
	WAIT_FOR(modem_restarts != 0, 5000);
	WAIT_FOR(!restart_runs, 20000);
	CHECK(logged("WATCHDOG BARKED") && !modem_dead && modem_restarts == 1, "started again");
	usleep(100000);
	CHECK(modem_restarts == 1 && !modem_dead, "that bark is not heard twice");
	nas_stop();
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "crash_stays", crash_stays },
	{ "irq_link", irq_link },
	{ "irq_link_no_room", irq_link_no_room },
	{ "irq_link_dead", irq_link_dead },
	{ "crash_refused", crash_refused },
	{ "crash_restarted", crash_restarted },
	{ "crash_again_and_again", crash_again_and_again },
	{ "give_up_ipa", give_up_ipa },
	{ "give_up_off", give_up_off },
	{ "give_up_on", give_up_on },
	{ "run_ends_meanwhile", run_ends_meanwhile },
	{ "crash_test_asked", crash_test_asked },
	{ "crash_test_unheard", crash_test_unheard },
	{ "crash_in_airplane_mode", crash_in_airplane_mode },
	{ "crash_watchdog", crash_watchdog },
	{ "qrtr_hello_again", qrtr_hello_again },
	{ "intent_told_again", intent_told_again },
	{ "data_too_long", data_too_long },
	{ "ipa_late_answer", ipa_late_answer },
	{ "rmtfs_no_pieces", rmtfs_no_pieces },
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
