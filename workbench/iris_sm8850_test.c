/*
 * The video decoder's driver (drivers/board/iris_*.c) run as a host program against a model of what it reaches: GCC, VIDEO_CC with
 * its PLLs and power domains, RPMh's sequencer and command database, the SMMU, TrustZone, the interrupt controller, and the unit
 * itself with a firmware that reads its queue and answers.
 *
 * The model's hard rules are the phone's. A block touched without its clock or its power never answers, and an access of the
 * unit's to memory that is not mapped stops the bus: either ends the scenario at once. The unit's memory is reached through the
 * driver's own page tables, and at every change of them the firmware's buffers must all still be mapped.
 *
 * The firmware's part of the conversation (what is answered to which command) follows the host tests of UniXNU/QcomIris
 * (tests/core_host.c and tests/session_host.c, commit d037ff989b174053979275f0cb444811fa397c86); its "video" is a word of the
 * tests' own, not a coded picture: what a real stream does is only known on the phone.
 *
 * And what calls the driver in the system, components/video/src/iris_decoder.c, on top of it (the scenarios sample_*), and
 * iris_encoder.c with iris_enc= (encodes_*): the firmware model looks at every sample of what it is to code.
 *
 *   iris_sm8850_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#pragma GCC diagnostic ignored "-Wformat"       /* (a uint64_t is an unsigned long here, and the driver's formats are the kernel's) */

#include "fakekernel.h"
#include "sys/ioccom.h"

#define KMA_NOPAGEWAIT          0
#define current_proc()          proc_find(0)

/* the log, whole */
static char text[1 << 20];
static size_t text_length;
static pthread_mutex_t text_lock = PTHREAD_MUTEX_INITIALIZER;

void test_log(const char *line);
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

/* the driver, whole, the parts without registers first (some have an rd() of their own) */
#define KERNEL 1
#define loader_log_line test_log
#include "board/iris_vpu_buffer.c"
#include "board/iris_buffers.c"
#include "board/iris_hfi.c"
#include "board/iris_system.c"
#pragma push_macro("round_page")
#undef round_page          /* (a function of its own there) */
#include "board/iris_iova.c"
#pragma pop_macro("round_page")
#define fail            session_fail
#include "board/iris_session.c"
#undef fail
#define resume          core_resume
#include "board/iris_core.c"
#undef resume
#include "board/iris_vpu.c"
#include "board/iris_videocc.c"

#define HAKIOS_MMIO_TEST 1
#include "board/scm.h"
int test_scm(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth, uint64_t *answer);
#define hakios_scm_call(function, arguments, first, second, third, answer) test_scm(function, arguments, first, second, third, 0, answer)
#define hakios_scm_call4        test_scm
uint64_t kvtophys(vm_offset_t va);
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size);
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size);
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags);
void ml_io_unmap(vm_offset_t va, vm_size_t size);
#include "board/iris_sm8850.c"
#undef HAKIOS_DEFINE_SAY
#define HAKIOS_DEFINE_SAY(both)
#define event           device_event
#include "board/iris_device.c"
#undef event

/* the caller's side, whole too: its open, ioctl and close are the node's */
#include <fcntl.h>
#define _SYS_IOCTL_H    1               /* (glibc's <sys/ioctl.h> would bring Linux's numbers for _IOR and the rest) */
static int user_open(const char *path);
static int user_ioctl(int fd, unsigned long command, void *data);
static int user_close(int fd);
#define open(path, flags)       user_open(path)
#define ioctl                   user_ioctl
#define close                   user_close
#include "../components/video/src/iris_decoder.c"
#include "../components/video/src/iris_encoder.c"
#undef open
#undef ioctl
#undef close

static unsigned failures_;
#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		failures_++; \
		fprintf(stderr, "  %s:%d: not so: %s (", __FILE__, __LINE__, #cond); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, ")\n"); \
	} \
} while (0)
#define WAIT_FOR(cond, ms_) do { \
	int left_ = (ms_); \
	while (!(cond) && left_-- > 0) { \
		usleep(1000); \
	} \
	CHECK(cond, "after %d ms", (ms_)); \
} while (0)

/* ---- the model: what a scenario breaks ----------------------------------------------------------------------------- */

static vm_offset_t dead;                /* this clock, PLL or power domain (its register's address) never comes on */
static unsigned scm_refuses;            /* this call of TrustZone's fails */
static bool fw_never_boots, fw_silent, fw_no_interrupt, touch_refuses;
static unsigned fw_silent_after;        /* so many pictures, then nothing more */
static bool fw_error_next;              /* a system error in place of the next picture */
static bool fw_skip_next;               /* an encoder's: nothing made of the next picture */

/* ---- the model: registers ------------------------------------------------------------------------------------------ */

lck_mtx_t hakios_rsc_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smmu_lock = { PTHREAD_MUTEX_INITIALIZER },
    hakios_mm_lock = { PTHREAD_MUTEX_INITIALIZER };
struct hakios_mm_votes hakios_mm_votes;

static pthread_mutex_t bus_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned touched;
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
phone_gone(uint64_t address, const char *why)
{
	fprintf(stderr, "  THE PHONE IS GONE: %#llx touched, %s\n  the last of the log:\n%s\n", (unsigned long long)address, why,
	    text + (text_length > 1500 ? text_length - 1500 : 0));
	_exit(1);
}

#define IN(address, base, size) ((address) >= (base) && (address) < (base) + (size))
#define GCC(o)          (KAANAPALI_GCC_BASE + (o))
#define CC(o)           (KAANAPALI_VIDEO_CC_BASE + (o))
#define VPU(o)          (KAANAPALI_IRIS_BASE + (o))
#define BANK            5u

static bool runs(vm_offset_t branch) { return (*cell(branch) & 1) && branch != dead; }
static bool domain_on(vm_offset_t gdscr) { return *cell(gdscr + 0x800000000ull) != 0 && gdscr != dead; }
static bool cc_reached(void) { return runs(GCC(GCC_VIDEO_AHB_CBCR)) && runs(GCC(GCC_VIDEO_XO_CBCR)); }

static const uint32_t branches[] = { CBCR_MVS0A, CBCR_MVS0B, CBCR_MVS0, CBCR_MVS0_FREERUN, CBCR_VPP1, CBCR_VPP0, CBCR_MVS0C,
	                             CBCR_MVS0C_FREERUN, CBCR_AHB, CBCR_XO, CBCR_TS_XO, CBCR_SLEEP };
static const uint32_t domains[] = { GDSC_MVS0A, GDSC_MVS0, GDSC_VPP1, GDSC_VPP0, GDSC_MVS0C };
static const uint32_t roots[] = { RCG_MVS0A, RCG_MVS0B, RCG_MVS0, RCG_MVS0C, RCG_AHB, RCG_XO };
static const uint32_t gcc_branches[] = { GCC_VIDEO_AHB_CBCR, GCC_VIDEO_AXI0_CBCR, GCC_VIDEO_AXI1_CBCR, GCC_VIDEO_XO_CBCR };
#define COUNT(a)        (sizeof(a) / sizeof((a)[0]))

static bool
listed(const uint32_t *list, size_t count, uint32_t offset)
{
	for (size_t i = 0; i < count; i++) {
		if (list[i] == offset) {
			return true;
		}
	}
	return false;
}

static void
reachable(vm_offset_t a)
{
	touched++;
	if (IN(a, KAANAPALI_VIDEO_CC_BASE, KAANAPALI_VIDEO_CC_SIZE)) {
		if (!cc_reached()) {
			phone_gone(a, "VIDEO_CC without its clocks of GCC's");
		}
	} else if (IN(a, KAANAPALI_IRIS_BASE, KAANAPALI_IRIS_SIZE)) {
		if (!cc_reached() || !domain_on(CC(GDSC_MVS0C)) || !runs(CC(CBCR_MVS0C)) || !(*cell(GCC(GCC_VIDEO_AXI1_CBCR)) & 1)) {
			phone_gone(a, "the unit without its controller's clock or power");
		}
		if (a < VPU(0xa0000) && !domain_on(CC(GDSC_MVS0))) {
			phone_gone(a, "the unit's core without its power");
		}
	} else if (!IN(a, KAANAPALI_GCC_BASE, KAANAPALI_GCC_SIZE) && !IN(a, RSC_PHYS, RSC_SIZE) && !IN(a, SMMU_PHYS, 0x2000ul) &&
	    !IN(a, SMMU_PHYS + (128 + BANK) * 0x1000ul, 0x1000ul)) {
		phone_gone(a, "not one of the driver's");
	}
}

/* ---- the model: RPMh ---- */

static struct { uint32_t address, data; } votes[1024];
static unsigned vote_count;
static uint32_t rsc_done;
static uint8_t database[0x20000 + 64] __attribute__((aligned(16)));
static const char *const names[] = { "xo.lvl", "mmcx.lvl", "mxc.lvl", "MM0", "MM1" };

static uint32_t
last_vote(const char *name)
{
	for (unsigned i = vote_count; i-- > 0;) {
		if (strcmp(names[votes[i].address / 0x1000 - 1], name) == 0) {
			return votes[i].data;
		}
	}
	return ~0u;
}

static void
database_made(void)
{
	struct cmd_db_header *db = (struct cmd_db_header *)database;
	struct cmd_db_entry *entry = (struct cmd_db_entry *)db->data;
	static const uint16_t levels[] = { 0, 64, 128, 192, 256, 320 };
	static const uint8_t bcm[] = { 0x40, 0x42, 0x0f, 0, 32, 0, 0, 0 };      /* unit 1000000, width 32 */

	db->magic[0] = 0xdb;
	db->magic[1] = 0x30;
	db->magic[2] = 0x03;
	db->magic[3] = 0x0c;
	db->slave[0] = (struct cmd_db_slave){ .id = 3, .header_offset = 0, .data_offset = 0x1000, .count = COUNT(names) };
	memcpy(db->data + 0x1000, levels, sizeof(levels));
	memcpy(db->data + 0x1100, bcm, sizeof(bcm));
	for (unsigned i = 0; i < COUNT(names); i++) {
		bool is_rail = strstr(names[i], ".lvl") != NULL;

		memcpy(entry[i].id, names[i], strlen(names[i]));
		entry[i].address = 0x1000 * (i + 1);
		entry[i].length = is_rail ? sizeof(levels) : sizeof(bcm);
		entry[i].offset = is_rail ? 0 : 0x100;
	}
}

/* ---- the model: the SMMU's tables ---- */

static uint64_t shared[4];

static uint8_t *
translate_or_null(uint32_t iova)
{
	const uint64_t *l2 = (const uint64_t *)(uintptr_t)shared[iova >> 30], *l3;
	uint64_t entry;

	if (l2 == NULL || !((entry = l2[iova >> 21 & 511]) & 1)) {
		return NULL;
	}
	l3 = (const uint64_t *)(uintptr_t)(entry & 0xfffffffff000ull);
	entry = l3[iova >> 12 & 511];
	return (entry & 3) == 3 ? (uint8_t *)(uintptr_t)(entry & 0xfffffffff000ull) + (iova & 0xfff) : NULL;
}

static uint8_t *
translate(uint32_t iova)
{
	uint8_t *at = translate_or_null(iova);

	if (at == NULL) {
		phone_gone(iova, "by the unit: not mapped, the bus stops");
	}
	return at;
}

/* ---- the model: the firmware ---- */

struct held {
	uint32_t type, index, iova, bytes, data;
	uint64_t tag;
};
static struct model_session {
	uint32_t id;
	bool in, out, told, resolution_wait, drain, ended;
	uint32_t width, height, depth;
	bool encoder, key_next, drained;
	uint32_t raw, lines, gop, bitrate, profile, since_key, resumed;  /* an encoder's: its picture's size, its rows, what it was told */
	uint32_t codec, resolution, vectors;    /* what it was told: the codec, the coded size, how many pictures' motion vectors */
	struct held inputs[64], outputs[64], internal[256];
	unsigned n_in, n_out, n_internal;
	unsigned decoded;
} fw_sessions[8];
static bool fw_authenticated, fw_running, line_up, gic_masked = true, fw_locked_out;
static unsigned fw_boots, fw_inits, fw_collapses, fw_pictures;
static uint32_t fw_control, fw_header;
static void (*gic_handler)(void *context, uint32_t intid);

static void
line(void)
{
	if (line_up && !gic_masked && gic_handler != NULL && !fw_no_interrupt) {
		gic_handler(NULL, IRIS_INTID);
	}
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context __unused)
{
	CHECK(intid == 206 && !edge, "%u", intid);
	gic_handler = handler;
	gic_masked = false;
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid __unused) { gic_masked = true; }
void gic_v3_spi_unmask(uint32_t intid __unused) { gic_masked = false; line(); }
void gic_v3_spi_detach(uint32_t intid __unused) { gic_handler = NULL; gic_masked = true; }

static struct qcom_iris_queue_table *fw_table(void) { return (struct qcom_iris_queue_table *)translate(*cell(VPU(QTBL_ADDR))); }

static void
fw_say(const void *message, uint32_t size)
{
	struct qcom_iris_queue_header *h = &fw_table()->q_hdr[QcomIrisMsgQ];
	uint8_t *queue = translate(h->start_addr);

	for (uint32_t i = 0; i < size; i++) {
		queue[(h->write_idx * 4 + i) % QCOM_IRIS_IFACEQ_QUEUE_SIZE] = ((const uint8_t *)message)[i];
	}
	h->write_idx = (h->write_idx * 4 + size) % QCOM_IRIS_IFACEQ_QUEUE_SIZE / 4;
	line_up = true;
}

static uint8_t fw_message[4096];
static struct qcom_iris_hfi_writer fw_writer;
static void fw_begin(uint32_t session) { qcom_iris_hfi_begin(&fw_writer, fw_message, sizeof(fw_message), session, ++fw_header); }
static void
fw_add(uint32_t type, uint32_t port, uint32_t flags, uint32_t kind, const void *payload, uint32_t size)
{
	qcom_iris_hfi_add(&fw_writer, type, flags, kind, port, 0, payload, size);
}
static void fw_end(void) { fw_say(fw_message, qcom_iris_hfi_size(&fw_writer)); }
static void
fw_answer(uint32_t session, uint32_t type, uint32_t port)
{
	fw_begin(session);
	fw_add(type, port, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, NULL, 0);
	fw_end();
}

static void
fw_buffer_done(uint32_t session, const struct held *b, uint32_t port, uint32_t data, uint32_t flags)
{
	struct qcom_iris_hfi_buffer d = { .type = b->type, .index = b->index, .base_address = b->iova, .buffer_size = b->bytes,
		.data_size = data, .timestamp = b->tag, .flags = flags };

	fw_begin(session);
	fw_add(HFI_CMD_BUFFER, port, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, &d, sizeof(d));
	fw_end();
}

static struct held
shift(struct held *list, unsigned *count, unsigned at)
{
	struct held b = list[at];

	memmove(list + at, list + at + 1, (--*count - at) * sizeof(*list));
	return b;
}

/* the tests' "coded picture": its size, its depth and a number from which the picture's every sample follows */
struct coded { uint32_t start, magic, width, height, depth, seed; };
#define CODED_MAGIC     0x49524953u
static uint16_t
sample_of(uint32_t seed, uint32_t x, uint32_t y, bool chroma, unsigned depth)
{
	uint32_t v = seed * 31 + x * 7 + y * 13 + (chroma ? 101 : 0);

	return depth == 10 ? (uint16_t)((v & 1023) << 6) : (uint16_t)(v & 255);
}

/* where it lies in the unit's input, behind the parameter sets and other NAL units; what came before it is kept for the tests */
static uint8_t fw_front[256];
static uint32_t fw_front_bytes;
static struct coded
fw_coded(const struct held *in)
{
	struct coded c = { 0 };
	uint32_t at = 0;

	CHECK(in->data >= sizeof(c) && in->data <= in->bytes, "%u bytes of %u", in->data, in->bytes);
	for (; at + sizeof(c) <= in->data; at++) {
		for (unsigned i = 0; i < sizeof(c); i++) {
			((uint8_t *)&c)[i] = *translate(in->iova + at + i);
		}
		if (c.start == 0x01000000 && c.magic == CODED_MAGIC) {
			fw_front_bytes = at;
			return c;
		}
		if (at < sizeof(fw_front)) {
			fw_front[at] = ((uint8_t *)&c)[0];
		}
	}
	CHECK(false, "not what was submitted");
	return c;
}

static void
fw_paint(const struct held *out, const struct coded *c)
{
	uint32_t wide = (c->width + 127) & ~127u, high = (c->height + 31) & ~31u, sample = c->depth == 10 ? 2 : 1;
	uint32_t stride = sample == 2 ? (wide * 2 + 255) & ~255u : wide;

	for (uint32_t row = 0; row < high * 3 / 2; row++) {
		bool chroma = row >= high;

		for (uint32_t x = 0; x < stride;) {
			uint8_t *at = translate(out->iova + row * stride + x);

			do {
				uint16_t v = x / sample < wide ? sample_of(c->seed, x / sample, chroma ? row - high : row, chroma, c->depth) : 0;

				memcpy(at, &v, sample);
				at += sample;
				x += sample;
			} while (x < stride && ((out->iova + row * stride + x) & 0xfff) != 0);
		}
	}
	CHECK(stride * high * 3 / 2 <= out->bytes, "a picture of %u in a buffer of %u", stride * high * 3 / 2, out->bytes);
}

static void
fw_settings(struct model_session *s, const struct coded *c)
{
	uint32_t wide = (c->width + 15) & ~15u, high = (c->height + 15) & ~15u;
	uint32_t resolution = wide << 16 | high, crop[2] = { 0, (wide - c->width) << 16 | (high - c->height) }, depth = c->depth << 16 | c->depth;
	uint32_t frames = HFI_BITMASK_FRAME_MBS_ONLY_FLAG, least = 6;

	fw_begin(s->id);
	fw_add(HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &resolution, 4);
	fw_add(HFI_PROP_CROP_OFFSETS, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_64_PACKED, crop, 8);
	fw_add(HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &depth, 4);
	fw_add(HFI_PROP_CODED_FRAMES, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &frames, 4);
	fw_add(HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &least, 4);
	fw_add(HFI_CMD_SETTINGS_CHANGE, HFI_PORT_BITSTREAM, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, NULL, 0);
	fw_end();
	s->width = c->width;
	s->height = c->height;
	s->depth = c->depth;
	s->resolution = resolution;
	s->resolution_wait = true;
}

static void
fw_decode(struct model_session *s)
{
	while (s->in && !s->resolution_wait && s->n_in != 0) {
		struct held in = s->inputs[0], out;
		struct coded c = fw_coded(&in);

		if (c.width != s->width || c.height != s->height || c.depth != s->depth) {
			fw_settings(s, &c);
			if (s->told && s->n_out != 0) {
				out = shift(s->outputs, &s->n_out, 0);
				fw_buffer_done(s->id, &out, HFI_PORT_RAW, 0, HFI_BUF_FW_FLAG_PSC_LAST);
			}
			s->told = true;
			return;
		}
		if (!s->out || s->n_out == 0) {
			return;
		}
		if (fw_silent_after != 0 && fw_pictures >= fw_silent_after) {
			fw_silent = true;
			return;
		}
		if (fw_error_next) {
			fw_error_next = false;
			fw_begin(0);
			fw_add(HFI_SYS_ERROR_WD_TIMEOUT, HFI_PORT_NONE, HFI_FW_FLAGS_SYSTEM_ERROR, HFI_PAYLOAD_NONE, NULL, 0);
			fw_end();
			fw_silent = true;
			return;
		}
		in = shift(s->inputs, &s->n_in, 0);
		out = shift(s->outputs, &s->n_out, 0);
		out.tag = in.tag;
		fw_paint(&out, &c);
		fw_pictures++;
		s->decoded++;
		fw_buffer_done(s->id, &in, HFI_PORT_BITSTREAM, 0, 0);
		fw_buffer_done(s->id, &out, HFI_PORT_RAW, out.bytes, 0);
	}
	if (s->drain && s->n_in == 0 && !s->resolution_wait && s->n_out != 0) {
		struct held out = shift(s->outputs, &s->n_out, 0);

		s->drain = false;
		out.tag = 0;
		fw_answer(s->id, HFI_CMD_DRAIN, HFI_PORT_BITSTREAM);
		fw_buffer_done(s->id, &out, HFI_PORT_RAW, 0, HFI_BUF_FW_FLAG_LAST);
	}
}

/* the coded picture of the encoder's model: parameter sets before a key frame, an access unit delimiter, a slice with its number */
static const uint8_t coded_sets[2][3][24] = {
	{ { 4, 0x67, 100, 0, 40 }, { 4, 0x68, 0xee, 0x3c, 0x80 }, { 0 } },
	/* (a real SPS's first bytes: main profile, level 4.1, with the 03 between its zeros) */
	{ { 5, 0x40, 1, 0x0c, 1, 0xff }, { 18, 0x42, 1, 1, 1, 0x60, 0, 0, 3, 0, 0xb0, 0, 0, 3, 0, 0, 3, 0, 123 }, { 4, 0x44, 1, 0xc1, 0x73 } },
};
#define CODED_AT        192     /* (not at the buffer's beginning) */

static void
fw_encode(struct model_session *s)
{
	while (s->in && s->out && s->n_in != 0 && s->n_out != 0 && !s->drained) {
		struct held in = shift(s->inputs, &s->n_in, 0), out = shift(s->outputs, &s->n_out, 0);
		uint32_t width = s->raw >> 16, height = s->raw & 0xffff, stride = s->lines >> 16, lines = s->lines & 0xffff, wrong = 0, n = 0, picture;
		uint32_t seed = (uint32_t)in.tag;
		bool hevc = s->codec == HFI_CODEC_ENCODE_HEVC, key = s->key_next || s->since_key > s->gop;
		uint8_t *at, bytes[128];

		if (fw_error_next) {
			fw_error_next = false;
			fw_begin(0);
			fw_add(HFI_SYS_ERROR_WD_TIMEOUT, HFI_PORT_NONE, HFI_FW_FLAGS_SYSTEM_ERROR, HFI_PAYLOAD_NONE, NULL, 0);
			fw_end();
			fw_silent = true;
			return;
		}
		if (fw_silent_after != 0 && fw_pictures >= fw_silent_after) {
			fw_silent = true;
			return;
		}
		CHECK(width != 0 && height != 0 && stride >= width && lines >= height && stride * lines / 2 * 3 <= in.data && in.data <= in.bytes,
		    "%ux%u in %ux%u, %u bytes", width, height, stride, lines, in.data);
		for (uint32_t row = 0; row < lines / 2 * 3; row++) {
			bool chroma = row >= lines;
			uint32_t y = MIN(chroma ? row - lines : row, (chroma ? height / 2 : height) - 1);

			for (uint32_t x = 0; x < stride; x++) {
				uint32_t edge = x < width ? x : chroma ? width - 2 + (x & 1) : width - 1;

				if (x == 0 || ((in.iova + row * stride + x) & 0xfff) == 0) {
					at = translate(in.iova + row * stride + x);
				}
				wrong += *at++ != sample_of(seed, edge, y, chroma, 8);
			}
		}
		CHECK(wrong == 0, "%u samples of picture %u", wrong, seed);
		for (unsigned i = 0; key && i < 3; i++) {
			const uint8_t *set = coded_sets[hevc][i];

			if (set[0] != 0) {
				memcpy(bytes + n, "\0\0\0\1", 4);
				memcpy(bytes + n + 4, set + 1, set[0]);
				n += 4 + set[0];
			}
		}
		memcpy(bytes + n, "\0\0\1", 3);
		n += 3;
		bytes[n++] = hevc ? (key ? 19 : 1) << 1 : key ? 0x65 : 0x41;
		bytes[n++] = 1;
		memcpy(bytes + n, &(uint32_t){ seed | 0x80808080 }, 4);
		n += 4;
		out.tag = in.tag;
		fw_pictures++;
		if (fw_skip_next) {
			fw_skip_next = false;
			n = 0;
		} else {
			s->since_key = key ? 1 : s->since_key + 1;
			s->key_next = false;
			CHECK(CODED_AT + n <= out.bytes, "room for it");
			memcpy(translate(out.iova + CODED_AT), bytes, n);
		}
		fw_buffer_done(s->id, &in, HFI_PORT_RAW, 0, 0);
		picture = key ? HFI_GEN2_PICTURE_IDR : HFI_GEN2_PICTURE_P;
		fw_begin(s->id);
		fw_add(HFI_PROP_PICTURE_TYPE, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &picture, 4);
		fw_add(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, &(struct qcom_iris_hfi_buffer){ .type = out.type,
		    .index = out.index, .base_address = out.iova, .buffer_size = out.bytes, .data_offset = CODED_AT, .data_size = n,
		    .timestamp = out.tag }, sizeof(struct qcom_iris_hfi_buffer));
		fw_end();
	}
	if (s->drain && s->n_in == 0 && s->n_out != 0) {
		struct held out = shift(s->outputs, &s->n_out, 0);

		s->drain = false;
		s->drained = true;                      /* (until both ends are resumed) */
		out.tag = 0;
		fw_answer(s->id, HFI_CMD_DRAIN, HFI_PORT_RAW);
		fw_buffer_done(s->id, &out, HFI_PORT_BITSTREAM, 0, HFI_BUF_FW_FLAG_LAST);
	}
}

static void
fw_buffer(struct model_session *s, const struct qcom_iris_hfi_buffer *b, uint32_t port)
{
	struct held h = { b->type, b->index, (uint32_t)b->base_address, b->buffer_size, b->data_size, b->timestamp };

	if (b->flags & HFI_BUF_HOST_FLAG_RELEASE) {
		for (unsigned i = 0; i < s->n_internal; i++) {
			if (s->internal[i].type == b->type && s->internal[i].iova == h.iova) {
				h = shift(s->internal, &s->n_internal, i);
				CHECK(port != HFI_PORT_NONE || b->type == HFI_BUFFER_PERSIST || b->type == HFI_BUFFER_ARP, "type %u has a port", b->type);
				fw_buffer_done(s->id, &h, port, 0, HFI_BUF_FW_FLAG_RELEASE_DONE);
				return;
			}
		}
		CHECK(false, "a buffer released that the firmware has not: type %u", b->type);
		return;
	}
	CHECK(b->base_address < 0x100000000ull && b->buffer_size != 0, "a buffer at %#llx", (unsigned long long)b->base_address);
	for (uint32_t at = 0; at < h.bytes; at += 4096) {
		(void)translate(h.iova + at);
	}
	(void)translate(h.iova + h.bytes - 1);
	if (b->type == (s->encoder ? HFI_BUFFER_RAW : HFI_BUFFER_BITSTREAM)) {
		CHECK((h.iova & 0xff) == 0, "aligned: %#x", h.iova);
		CHECK(!s->drain, "nothing is given while it drains");
		s->inputs[s->n_in++] = h;
	} else if (b->type == (s->encoder ? HFI_BUFFER_BITSTREAM : HFI_BUFFER_RAW)) {
		s->outputs[s->n_out++] = h;
	} else {
		if (b->type == HFI_BUFFER_COMV && !s->encoder) {
			/* the firmware's own sum: 256 bytes a macroblock (H.264: 128 at least) for each picture it was told of. A real one
			 * refused the start for less (3840x2160 HEVC, "calculated 0x1fe0000": QcomIris, src/IrisSession.c) */
			uint32_t blocks = (s->resolution >> 20) * ((s->resolution & 0xffff) >> 4);

			CHECK(blocks != 0 && s->vectors != 0 && h.bytes >= blocks * (s->codec == HFI_CODEC_DECODE_HEVC ? 256 : 128) * s->vectors,
			    "motion vectors: %u bytes for %u blocks, %u pictures", h.bytes, blocks, s->vectors);
		}
		CHECK(s->n_internal < COUNT(s->internal), "too many");
		s->internal[s->n_internal++] = h;
	}
}

static void
fw_session(uint32_t id, const struct qcom_iris_hfi_packet *p)
{
	struct model_session *s = NULL;
	struct held b;

	for (unsigned i = 0; i < COUNT(fw_sessions); i++) {
		if (fw_sessions[i].id == id) {
			s = &fw_sessions[i];
		}
	}
	if (s == NULL) {
		CHECK(false, "a command %#x for session %u, which is not open", p->type, id);
		return;
	}
	switch (p->type) {
	case HFI_CMD_BUFFER:
		fw_buffer(s, (const struct qcom_iris_hfi_buffer *)(const void *)p->payload, p->port);
		break;
	case HFI_CMD_START:
		*((p->port == HFI_PORT_RAW) != s->encoder ? &s->out : &s->in) = true;
		break;
	case HFI_CMD_RESUME:
		CHECK(!s->encoder || s->drained, "resumed after a drain only");
		s->resumed |= 1u << p->port;
		if (s->resumed == (1u << HFI_PORT_RAW | 1u << HFI_PORT_BITSTREAM)) {
			s->drained = false;
			s->resumed = 0;
		}
		s->resolution_wait = p->port == HFI_PORT_BITSTREAM && p->size > 32 && p->payload[0] == HFI_CMD_SETTINGS_CHANGE ? false : s->resolution_wait;
		break;
	case HFI_PROP_CODEC:
		s->codec = p->payload[0];
		s->encoder = s->codec == HFI_CODEC_ENCODE_AVC || s->codec == HFI_CODEC_ENCODE_HEVC;
		s->key_next = true;
		break;
	case HFI_PROP_RAW_RESOLUTION: s->raw = p->payload[0]; break;
	case HFI_PROP_LINEAR_STRIDE_SCANLINE: s->lines = p->payload[0]; break;
	case HFI_PROP_MAX_GOP_FRAMES: s->gop = p->payload[0]; break;
	case HFI_PROP_TOTAL_BITRATE: s->bitrate = p->payload[0]; break;
	case HFI_PROP_PROFILE: s->profile = p->payload[0]; break;
	case HFI_PROP_REQUEST_SYNC_FRAME: s->key_next = true; break;
	case HFI_PROP_SEQ_HEADER_MODE:
		CHECK(p->payload[0] == HFI_SEQ_HEADER_PREFIX_WITH_SYNC_FRAME, "parameter sets with every key frame: %u", p->payload[0]);
		break;
	case HFI_PROP_BITSTREAM_RESOLUTION:
		s->resolution = p->port == HFI_PORT_BITSTREAM ? p->payload[0] : s->resolution;
		break;
	case HFI_PROP_COMV_BUFFER_COUNT:
		s->vectors = p->payload[0];
		break;
	case HFI_CMD_DRAIN:
		s->drain = true;
		break;
	case HFI_CMD_STOP:
		if ((p->port == HFI_PORT_RAW) != s->encoder) {
			while (s->n_out != 0) {
				b = shift(s->outputs, &s->n_out, 0);
				fw_buffer_done(id, &b, p->port, 0, 0);
			}
			s->out = false;
		} else {
			while (s->n_in != 0) {
				b = shift(s->inputs, &s->n_in, 0);
				fw_buffer_done(id, &b, p->port, 0, 0);
			}
			s->in = false;
		}
		fw_answer(id, HFI_CMD_STOP, p->port);
		break;
	case HFI_CMD_CLOSE:
		memset(s, 0, sizeof(*s));
		fw_answer(id, HFI_CMD_CLOSE, HFI_PORT_NONE);
		return;
	default:
		break;
	}
	if (s->encoder) {
		fw_encode(s);
	} else {
		fw_decode(s);
	}
}

/* the unit's doorbell: what is in the command queue is done at once */
static void
fw_doorbell(void)
{
	static uint32_t copy[1024];
	struct qcom_iris_queue_header *h = &fw_table()->q_hdr[QcomIrisCmdQ];
	const uint8_t *queue = translate(h->start_addr);

	while (fw_running && !fw_silent && h->read_idx != h->write_idx) {
		const struct qcom_iris_hfi_header *m = (const void *)copy;
		uint32_t size;

		memcpy(&size, queue + h->read_idx * 4, 4);
		if (size < 64 || size > sizeof(copy)) {
			CHECK(false, "a message of %u bytes", size);
			return;
		}
		for (uint32_t i = 0; i < size; i++) {
			((uint8_t *)copy)[i] = queue[(h->read_idx * 4 + i) % QCOM_IRIS_IFACEQ_QUEUE_SIZE];
		}
		h->read_idx = (h->read_idx * 4 + size) % QCOM_IRIS_IFACEQ_QUEUE_SIZE / 4;
		CHECK(qcom_iris_hfi_valid(copy, size), "a message that is not one");
		for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(copy, NULL); p != NULL; p = qcom_iris_hfi_next(copy, p)) {
			if (m->session_id != 0) {
				fw_session(m->session_id, p);
			} else if (p->type == HFI_CMD_INIT) {
				fw_inits++;
				fw_answer(0, HFI_CMD_INIT, HFI_PORT_NONE);
			} else if (p->type == HFI_CMD_OPEN) {
				unsigned free_ = 0;

				while (fw_sessions[free_].id != 0) {
					free_++;
				}
				memset(&fw_sessions[free_], 0, sizeof(fw_sessions[0]));
				fw_sessions[free_].id = p->payload[0];
			} else if (p->type == HFI_PROP_IMAGE_VERSION) {
				char version[128] = "QC_IMAGE_VERSION_STRING=the test's";

				fw_begin(0);
				fw_add(HFI_PROP_IMAGE_VERSION, HFI_PORT_NONE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRING, version, sizeof(version));
				fw_end();
			} else if (p->type == HFI_CMD_POWER_COLLAPSE) {
				fw_control |= CTRL_STATUS_PC_READY;
				fw_collapses++;
			}
			if (fw_silent) {
				break;
			}
		}
	}
}

/* the driver has changed its tables: whatever the firmware still has must be there */
void
hakios_touch_smmu_flush(void)
{
	pthread_mutex_lock(&bus_lock);
	if (fw_running) {
		for (unsigned i = 0; i < COUNT(fw_sessions); i++) {
			struct model_session *s = &fw_sessions[i];

			for (unsigned n = 0; n < s->n_in + s->n_out + s->n_internal; n++) {
				const struct held *b = n < s->n_in ? &s->inputs[n] : n < s->n_in + s->n_out ? &s->outputs[n - s->n_in] :
				    &s->internal[n - s->n_in - s->n_out];

				if (translate_or_null(b->iova) == NULL || translate_or_null(b->iova + b->bytes - 1) == NULL) {
					phone_gone(b->iova, "taken away from under the running unit");
				}
			}
		}
	}
	pthread_mutex_unlock(&bus_lock);
}

bool
hakios_touch_smmu_share_gigabyte(unsigned gigabyte, uint64_t l2, uint32_t *in)
{
	if (touch_refuses) {
		return false;
	}
	CHECK(gigabyte == 1 || gigabyte == 2, "%u", gigabyte);
	if (l2 == 0 && fw_running) {
		phone_gone(gigabyte, "the unit's memory taken away while it runs");
	}
	shared[gigabyte] = l2;
	*in = BANK;
	return true;
}

static void
power_lost(void)
{
	/* the core's power gone: the firmware must be started anew, and holds nothing */
	fw_running = false;
	fw_control = 0;
	line_up = false;
}

static uint32_t
model_rd(vm_offset_t a)
{
	uint32_t v = *cell(a), offset = (uint32_t)(a - KAANAPALI_VIDEO_CC_BASE);

	if (IN(a, KAANAPALI_GCC_BASE, KAANAPALI_GCC_SIZE)) {
		return listed(gcc_branches, COUNT(gcc_branches), (uint32_t)(a - KAANAPALI_GCC_BASE)) ? (v & 0x7fffffff) | (runs(a) ? 0 : 1u << 31) : v;
	} else if (IN(a, KAANAPALI_VIDEO_CC_BASE, KAANAPALI_VIDEO_CC_SIZE)) {
		if (listed(branches, COUNT(branches), offset)) {
			return (v & 0x7fffffff) | (runs(a) ? 0 : 1u << 31);
		} else if (listed(domains, COUNT(domains), offset - 4)) {
			return domain_on(a - 4) ? 1u << 16 : 1u << 15;
		} else if (offset == MEM_MVS0_FREERUN) {
			return (v & ~(3u << 10)) | (v & 8 ? 0 : 3u << 10);
		} else if (offset < 0x4000 && (offset & 0xfff) == PLL_OFF_MODE) {
			return (v & 0x7fffffff) | (a != dead && (v & PLL_RESET_N) && (*cell(a + PLL_OFF_OPMODE) & 1) ? 1u << 31 : 0);
		}
	} else if (a == VPU(CTRL_STATUS)) {
		return fw_control;
	} else if (a == VPU(WRAPPER_TZ_CPU_STATUS)) {
		return 1;
	} else if (a == VPU(WRAPPER_INTR_STATUS)) {
		return line_up ? WRAPPER_INTR_STATUS_A2H : 0;
	} else if (a == VPU(WRAPPER_CORE_POWER_STATUS)) {
		return domain_on(CC(GDSC_MVS0)) ? 3 : 1;
	} else if (a == VPU(VCODEC_SS_IDLE_STATUSN)) {
		return VPU_IDLE_BITS;
	} else if (a == VPU(AON_WRAPPER_MVP_NOC_LPI_STATUS) || a == VPU(WRAPPER_IRIS_CPU_NOC_LPI_STATUS) ||
	    a == VPU(AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_STATUS)) {
		return NOC_LPI_STATUS_DONE;
	} else if (a == VPU(AON_WRAPPER_MVP_NOC_RESET_ACK)) {
		return *cell(VPU(AON_WRAPPER_MVP_NOC_RESET_REQ));
	} else if (a == RSC_PHYS) {
		return 3u << 16;
	} else if (a == RSC_PHYS + 0xd00 + RPMH_LAYOUT_V3.status) {
		return 1;
	} else if (a == RSC_PHYS + 0xd00 + TCS_IRQ_STATUS) {
		return rsc_done;
	} else if (a == SMMU_PHYS + SMMU_IDR0) {
		return 64;
	} else if (IN(a, SMMU_PHYS + SMMU_S2CR(0), 4 * 64ul) && v == 0 && *cell(a - 0x400) == 0) {
		return 2u << 16;
	}
	return v;
}

static void
model_wr(vm_offset_t a, uint32_t v)
{
	uint32_t offset = (uint32_t)(a - KAANAPALI_VIDEO_CC_BASE);

	*cell(a) = v;
	if (IN(a, KAANAPALI_VIDEO_CC_BASE, KAANAPALI_VIDEO_CC_SIZE)) {
		if (listed(roots, COUNT(roots), offset)) {
			*cell(a) = a == dead ? v : v & ~1u;
		} else if (listed(domains, COUNT(domains), offset)) {
			*cell(a + 0x800000000ull) = !(v & 1);
			if (offset == GDSC_MVS0C && (v & 1)) {
				power_lost();
			}
		}
	} else if (a == VPU(CTRL_INIT) && v == 1) {
		if (fw_authenticated && !fw_never_boots && !fw_locked_out) {
			CHECK(*cell(VPU(QTBL_INFO)) == 1 && *cell(VPU(UC_REGION_SIZE)) >= QCOM_IRIS_QUEUE_BYTES + 4096, "the queues told");
			(void)translate(*cell(VPU(UC_REGION_ADDR)) + *cell(VPU(UC_REGION_SIZE)) - 1);
			fw_running = true;
			fw_boots++;
			fw_control = 1u << 30 | 1;
		}
	} else if (a == VPU(CPU_IC_SOFTINT)) {
		if (fw_running) {
			fw_doorbell();
			line();
		}
	} else if (a == VPU(CPU_CS_A2HSOFTINTCLR)) {
		line_up = false;
	} else if (a == RSC_PHYS + 0xd00 + TCS_IRQ_CLEAR) {
		rsc_done &= ~v;
	} else if (a == RSC_PHYS + 0xd00 + RPMH_LAYOUT_V3.control && (v & TCS_CONTROL_TRIGGER)) {
		struct hakios_rpmh_layout l = RPMH_LAYOUT_V3;

		if ((*cell(RSC_PHYS + 0xd00 + l.cmd_enable) & 1) && vote_count < COUNT(votes)) {
			votes[vote_count].address = *cell(RSC_PHYS + 0xd00 + l.msgid + 4);
			votes[vote_count++].data = *cell(RSC_PHYS + 0xd00 + l.msgid + 8);
		}
		rsc_done |= 1;
	}
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t v;

	pthread_mutex_lock(&bus_lock);
	reachable(address);
	v = model_rd(address);
	pthread_mutex_unlock(&bus_lock);
	return v;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	pthread_mutex_lock(&bus_lock);
	reachable(address);
	model_wr(address, value);
	pthread_mutex_unlock(&bus_lock);
}

/* ---- the model: memory, the board, TrustZone ----------------------------------------------------------------------- */

static uint8_t carveout[IRIS_CARVEOUT_SIZE] __attribute__((aligned(4096)));
static bool carveout_closed;
static uint8_t file[0x9000];

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys == CMD_DB_PHYS ? (vm_offset_t)database : phys; }
void ml_io_unmap(vm_offset_t va __unused, vm_size_t size __unused) {}
uint64_t kvtophys(vm_offset_t va) { return va; }
uint64_t proc_uniqueid(proc_t p __unused) { return 77; }
bool hakios_board_named(const char *name) { return strcmp(name, "pandora") == 0; }

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags)
{
	CHECK(phys == IRIS_CARVEOUT && size == IRIS_CARVEOUT_SIZE && flags == VM_WIMG_WCOMB, "%#lx", (unsigned long)phys);
	if (carveout_closed) {
		phone_gone(phys, "memory that is TrustZone's now");
	}
	memset(carveout, 0xa5, sizeof(carveout));
	return (vm_offset_t)carveout;
}

static bool no_file;
const uint8_t *
hakios_nw_fw_file(const char *dir, const char *name, uint64_t *size, int *disk_out __unused)
{
	CHECK(strcmp(dir, "fw") == 0 && strcmp(name, "vpu40_2v.mbn") == 0, "%s/%s", dir, name);
	*size = sizeof(file);
	return no_file ? NULL : file;
}

int
test_scm(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth, uint64_t *answer)
{
	static bool header_taken, memory_taken;
	static unsigned divided;
	unsigned call = function & 0xffff;

	CHECK((function & 0xffff0000u) == 0x42000000u, "%#llx", (unsigned long long)function);
	*answer = 0;
	if (call == scm_refuses) {
		return -1;
	}
	switch (call) {
	case SCM_PAS_IS_SUPPORTED:
		CHECK(first == 9 && arguments == 1, "unit %llu", (unsigned long long)first);
		*answer = 1;
		return 0;
	case SCM_PAS_SHUTDOWN:
		header_taken = memory_taken = fw_authenticated = carveout_closed = false;
		pthread_mutex_lock(&bus_lock);
		power_lost();
		memset(fw_sessions, 0, sizeof(fw_sessions));
		pthread_mutex_unlock(&bus_lock);
		return 0;
	case SCM_PAS_INIT_IMAGE:
		/* the ELF header with the table, the hashes behind it */
		CHECK(first == 9 && arguments == 0x82 && memcmp((const void *)(uintptr_t)second, "\177ELF", 4) == 0, "%#llx", (unsigned long long)arguments);
		CHECK(*(const uint8_t *)(uintptr_t)(second + 0x1000) == 0x77, "the hashes follow");
		header_taken = true;
		return 0;
	case SCM_PAS_MEM_SETUP:
		CHECK(first == 9 && arguments == 3 && second == IRIS_CARVEOUT && third == 0x5000 && header_taken, "%#llx", (unsigned long long)third);
		memory_taken = true;
		return 0;
	case SCM_PAS_AUTH_AND_RESET:
		CHECK(header_taken && memory_taken, "in Linux's order");
		CHECK(carveout[0] == 0x11 && carveout[0xfff] == 0x11 && carveout[0x1000] == 0x22 && carveout[0x1fff] == 0x22 && carveout[0x2000] == 0x22 &&
		    carveout[0x20ff] == 0x22 && carveout[0x2100] == 0 && carveout[0x4fff] == 0 && carveout[0x5000] == 0xa5, "the segments in their places");
		fw_authenticated = carveout_closed = true;
		return 0;
	case SCM_CALL(0xc, 8):
		CHECK(arguments == 4 && ((first == 1 && second == 0 && third == 0x01000000 && fourth == 0x24800000) ||
		    (first == 5 && second == 0 && third == 0x25800000 && fourth == 0xda400000)), "region %llu", (unsigned long long)first);
		divided++;
		return 0;
	case SCM_CALL(1, 0xa):
		CHECK(arguments == 2 && divided >= 2, "%llu", (unsigned long long)arguments);
		fw_locked_out = first == 0;
		return 0;
	}
	CHECK(false, "a call of TrustZone's nobody makes: %#x", call);
	return -1;
}

static void put(uint8_t *at, uint64_t value, unsigned bytes) { while (bytes-- > 0) { *at++ = (uint8_t)value; value >>= 8; } }

/* a signed image as the phones' are: headers, hashes, two segments, relocatable; 32 or 64 bit */
static void
file_made(uint8_t *f, bool wide)
{
	static const struct { uint32_t type, flags, offset, place, bytes, in_file; } s[] = {
		{ 0, 7u << 24, 0, 0, 0, 0x100 }, { 0, 2u << 24 | 1u << 27, 0x1000, 0, 0x1000, 0x1000 },
		{ 1, 5 | 1u << 27, 0x2000, 0x500000, 0x1000, 0x1000 }, { 1, 6 | 1u << 27, 0x3000, 0x501000, 0x4000, 0x1100 },
	};

	memset(f, 0, sizeof(file));
	memcpy(f, wide ? "\177ELF\2\1\1" : "\177ELF\1\1\1", 7);
	put(f + (wide ? 32 : 28), wide ? 64 : 52, 4);
	put(f + (wide ? 54 : 42), wide ? 56 : 32, 2);
	put(f + (wide ? 56 : 44), COUNT(s), 2);
	for (unsigned i = 0; i < COUNT(s); i++) {
		uint8_t *e = f + (wide ? 64 + 56 * i : 52 + 32 * i);

		put(e, s[i].type, 4);
		put(e + (wide ? 4 : 24), s[i].flags, 4);
		put(e + (wide ? 8 : 4), s[i].offset, wide ? 8 : 4);
		put(e + (wide ? 24 : 12), s[i].place, wide ? 8 : 4);
		put(e + (wide ? 32 : 16), i == 0 ? 0x1000 : s[i].in_file, wide ? 8 : 4);
		put(e + (wide ? 40 : 20), s[i].bytes, wide ? 8 : 4);
	}
	memset(f + 0x1000, 0x77, 0x1000);
	memset(f + 0x2000, 0x11, 0x1000);
	memset(f + 0x3000, 0x22, 0x1100);
}

/* ---- the scenarios ------------------------------------------------------------------------------------------------- */

static void
start(const char *args)
{
	static char line_[200];

	database_made();
	if (file[0] == 0) {
		file_made(file, false);
	}
	for (unsigned i = 0; i < COUNT(domains); i++) {
		*cell(CC(domains[i])) = 1;
	}
	snprintf(line_, sizeof(line_), "iris_delay=0 %s", args);
	boot_args = line_;
	fake_delay_divisor = 1000;
	hakios_iris_init();
}

/* everything as it was, but for the rails: they stay (iris_rail_idle) */
static void
given_back(bool streams_too)
{
	lck_mtx_lock(&iris_lock);
	for (unsigned i = 0; i < COUNT(gcc_branches); i++) {
		CHECK((*cell(GCC(gcc_branches[i])) & 1) == 0, "GCC's clock %#x is off", gcc_branches[i]);
	}
	for (unsigned i = 0; i < COUNT(branches); i++) {
		CHECK((*cell(CC(branches[i])) & 1) == 0, "VIDEO_CC's clock %#x is off", branches[i]);
	}
	for (unsigned i = 0; i < COUNT(domains); i++) {
		CHECK((*cell(CC(domains[i])) & 1) == 1, "the power domain %#x is off", domains[i]);
	}
	for (unsigned i = 0; i < 4; i++) {
		CHECK((*cell(CC(0x1000 * i + PLL_OFF_OPMODE)) & 1) == 0, "PLL %u stands", i);
	}
	CHECK(last_vote("MM1") == 1u << 30 || last_vote("MM1") == ~0u, "the bus's vote withdrawn: %#x", last_vote("MM1"));
	CHECK(!iris_core.powered && kept == NULL && dma_total == 0, "memory: %llu", (unsigned long long)dma_total);
	CHECK(!fw_authenticated, "TrustZone has let the unit go");
	if (streams_too) {
		for (unsigned i = 0; i < 64; i++) {
			CHECK(*cell(SMMU_PHYS + SMMU_SMR(i)) == 0, "stream group %u", i);
		}
		CHECK(shared[1] == 0 && shared[2] == 0, "the bank's gigabytes");
	}
	lck_mtx_unlock(&iris_lock);
}

static void
ended_badly(void)
{
	WAIT_FOR(told("the unit is off again") || told("NOT AVAILABLE"), 9000);
	WAIT_FOR(shared[1] == 0 && shared[2] == 0, 1000);
	CHECK(!told("IT WORKS"), "it does not");
	CHECK(fake_dev_open("hakios-iris", 0) == -1, "no node");
	given_back(true);
}

static void
off(void)
{
	start("");
	usleep(20000);
	CHECK(touched == 0 && text_length == 0, "nothing said, nothing touched");
}

static void
one_look(void)
{
	start("iris=1");
	WAIT_FOR(told("IT WORKS"), 9000);
	WAIT_FOR(shared[1] == 0 && shared[2] == 0, 1000);
	CHECK(told("firmware \"QC_IMAGE_VERSION_STRING=the test's\"") && told("firmware loaded: 2 segments, 20 KB, relocatable"), "said");
	CHECK(iris_interrupts != 0 && fw_inits == 1 && fw_boots == 1, "%llu interrupts", (unsigned long long)iris_interrupts);
	CHECK(last_vote("mmcx.lvl") == 4 && last_vote("mxc.lvl") == 4, "nominal: %u %u", last_vote("mmcx.lvl"), last_vote("mxc.lvl"));
	CHECK(fake_dev_open("hakios-iris", 0) == -1, "no node at level 1");
	given_back(true);
}

static void
wide_file(void)
{
	file_made(file, true);
	start("iris=1 iris_rail_idle=64");
	WAIT_FOR(told("IT WORKS"), 9000);
	WAIT_FOR(shared[1] == 0 && shared[2] == 0, 1000);
	CHECK(last_vote("mmcx.lvl") == 1 && last_vote("mxc.lvl") == 1, "down to low SVS: %u", last_vote("mmcx.lvl"));
	given_back(true);
}

static void
no_firmware(void)
{
	no_file = true;
	start("iris=2");
	WAIT_FOR(told("nothing is touched"), 5000);
	CHECK(touched == 0 && vote_count == 0, "and so it is");
}

static void
bad_firmware(void)
{
	file_made(file, false);
	put(file + 52 + 32 * 2 + 16, 0x20000, 4);       /* a segment past the file's end */
	start("iris=2");
	ended_badly();
	CHECK(told("a segment past the file's end"), "said");
}

static void
trustzone_refuses(void)
{
	scm_refuses = SCM_PAS_AUTH_AND_RESET;
	start("iris=2");
	ended_badly();
	CHECK(told("not authenticated"), "said");
}

static void
header_refused(void)
{
	scm_refuses = SCM_PAS_INIT_IMAGE;
	start("iris=2");
	ended_badly();
	CHECK(told("header refused"), "said");
}

static void
space_not_divided(void)
{
	scm_refuses = SCM_CALL(0xc, 8);
	start("iris=2");
	ended_badly();
	CHECK(told("not divided"), "said");
}

static void
touch_busy(void)
{
	touch_refuses = true;
	start("iris=2");
	ended_badly();
	CHECK(touched == 0, "%u", touched);
}

static void
no_start(void)
{
	fw_never_boots = true;
	start("iris=2");
	ended_badly();
	CHECK(told("the firmware did not start"), "said");
}

static void
no_answer(void)
{
	fw_silent = true;
	start("iris=2");
	ended_badly();
	CHECK(told("no answer"), "said");
}

static void
no_interrupt(void)
{
	fw_no_interrupt = true;
	start("iris=1");
	WAIT_FOR(told("IT WORKS"), 9000);
	CHECK(told("without one interrupt"), "said");
	WAIT_FOR(shared[1] == 0 && shared[2] == 0, 1000);
	given_back(true);
}

static void part_dead(vm_offset_t what) { dead = what; start("iris=2"); ended_badly(); CHECK(told("step "), "said which"); }
static void dead_gcc(void) { part_dead(GCC(GCC_VIDEO_AHB_CBCR)); }
static void dead_xo(void) { part_dead(GCC(GCC_VIDEO_XO_CBCR)); }
static void dead_root(void) { part_dead(CC(RCG_MVS0)); }
static void dead_pll(void) { part_dead(CC(PLL2_BASE)); }
static void dead_controller_domain(void) { part_dead(CC(GDSC_MVS0C)); }
static void dead_controller_clock(void) { part_dead(CC(CBCR_MVS0C)); }
static void dead_core_domain(void) { part_dead(CC(GDSC_MVS0)); }
static void dead_core_clock(void) { part_dead(CC(CBCR_MVS0B)); }
static void dead_pipe_domain(void) { part_dead(CC(GDSC_VPP1)); }

/* ---- level 2 */

#define NODE            "hakios-iris"
#define GUARD           0xee

static void
start_open(void)
{
	start("iris=2");
	WAIT_FOR(told("/dev/hakios-iris is there"), 9000);
	CHECK(fake_dev_open(NODE, 0) == 0, "the node opens");
}

static uint32_t
session_made(uint32_t codec, uint32_t width, uint32_t height)
{
	struct hakios_iris_open o = { .codec = codec, .width = width, .height = height };
	int result = fake_dev_ioctl(NODE, HAKIOS_IRIS_OPEN, &o);

	CHECK(result == 0 && o.id != 0 && o.input_bytes >= width * height / 2, "open: %d, %u bytes", result, o.input_bytes);
	return o.id;
}

static int
given(uint32_t id, uint32_t width, uint32_t height, uint32_t depth, uint32_t seed)
{
	struct coded c = { 0x01000000, CODED_MAGIC, width, height, depth, seed };
	struct hakios_iris_submit s = { .id = id, .timeout_ms = 500, .data = (uintptr_t)&c, .bytes = sizeof(c), .tag = seed };

	return fake_dev_ioctl(NODE, HAKIOS_IRIS_SUBMIT, &s);
}

static int
event_of(uint32_t id, struct hakios_iris_receive *r, uint32_t ms)
{
	*r = (struct hakios_iris_receive){ .id = id, .timeout_ms = ms };
	return fake_dev_ioctl(NODE, HAKIOS_IRIS_RECEIVE, r);
}

/* the picture taken into planes of rows longer than it, and every sample and every byte beside it looked at */
static void
picture_right(uint32_t id, const struct hakios_iris_receive *r, uint32_t width, uint32_t height, uint32_t depth)
{
	uint32_t sample = depth == 10 ? 2 : 1, stride = width * sample + 34, wrong = 0;
	uint8_t *luma = malloc(stride * height), *chroma = malloc(stride * (height / 2 + 1));
	struct hakios_iris_picture p = { .id = id, .index = r->index, .luma = (uintptr_t)luma, .chroma = (uintptr_t)chroma,
		.luma_stride = stride, .chroma_stride = stride, .width = r->width, .height = r->height };
	int result;

	memset(luma, GUARD, stride * height);
	memset(chroma, GUARD, stride * (height / 2 + 1));
	CHECK(r->width == width && r->height == height && r->depth == depth, "%ux%u of %u bits", r->width, r->height, r->depth);
	result = fake_dev_ioctl(NODE, HAKIOS_IRIS_PICTURE, &p);
	CHECK(result == 0, "%d", result);
	for (uint32_t row = 0; row < height + height / 2 && result == 0; row++) {
		bool is_chroma = row >= height;
		const uint8_t *line_ = is_chroma ? chroma + stride * (row - height) : luma + stride * row;

		for (uint32_t x = 0; x < width; x++) {
			uint16_t v = 0;

			memcpy(&v, line_ + x * sample, sample);
			wrong += v != sample_of((uint32_t)r->tag, x, is_chroma ? row - height : row, is_chroma, depth);
		}
		wrong += line_[width * sample] != GUARD || line_[stride - 1] != GUARD;
	}
	CHECK(wrong == 0, "%u samples of picture %u", wrong, (uint32_t)r->tag);
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_PICTURE, &p) == EINVAL, "only once");
	free(luma);
	free(chroma);
}

/* a whole stream: `count' pictures in, all of them out in order, and the end */
static void
whole_stream(uint32_t id, uint32_t width, uint32_t height, uint32_t depth, uint32_t from, uint32_t count)
{
	struct hakios_iris_session s = { .id = id };
	struct hakios_iris_receive r;
	uint32_t in = from, out = from;
	int result;

	while (in < from + count) {
		result = given(id, width, height, depth, in);
		if (result == 0) {
			in++;
		}
		CHECK(result == 0 || result == EAGAIN, "submit: %d", result);
		if (result != 0 && result != EAGAIN) {
			return;
		}
		while (event_of(id, &r, in - out > 3 ? 1000 : 0) == 0) {
			CHECK((r.flags & HAKIOS_IRIS_DECODED) && r.tag == out, "flags %u, picture %llu for %u", r.flags, (unsigned long long)r.tag, out);
			picture_right(id, &r, width, height, depth);
			out++;
		}
	}
	CHECK((result = fake_dev_ioctl(NODE, HAKIOS_IRIS_DRAIN, &s)) == 0, "drain: %d", result);
	while ((result = event_of(id, &r, 1000)) == 0 && !(r.flags & HAKIOS_IRIS_LAST)) {
		CHECK((r.flags & HAKIOS_IRIS_DECODED) && r.tag == out, "picture %llu for %u", (unsigned long long)r.tag, out);
		picture_right(id, &r, width, height, depth);
		out++;
	}
	CHECK(result == 0 && out == from + count, "the end: %d after %u", result, out - from);
}

static void
closed(uint32_t id)
{
	struct hakios_iris_session s = { .id = id };

	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_CLOSE, &s) == 0, "close");
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_CLOSE, &s) == EBADF, "gone");
}

static void
decodes_h264(void)
{
	struct hakios_iris_info info;
	uint32_t id;

	start_open();
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_INFO, &info) == 0 && info.abi == HAKIOS_IRIS_ABI && info.sessions == 0, "info");
	id = session_made(HAKIOS_IRIS_H264, 1920, 1080);
	whole_stream(id, 1920, 1080, 8, 1, 20);
	whole_stream(id, 1920, 1080, 8, 21, 5);               /* (after a drain it goes on) */
	closed(id);
	CHECK(fw_sessions[0].id == 0, "closed in the unit too");
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_INFO, &info) == 0 && info.pictures == 25 && info.recoveries == 0 && info.sessions == 0,
	    "%llu pictures", (unsigned long long)info.pictures);
	WAIT_FOR(!iris_core.powered, 4000);             /* collapsed by itself */
	CHECK(fw_collapses == 1 && fw_boots == 2, "%u boots", fw_boots);
	lck_mtx_lock(&iris_lock);
	CHECK(dma_total == 0 && kept == NULL, "all of its memory back: %llu", (unsigned long long)dma_total);
	lck_mtx_unlock(&iris_lock);
}

static void
hevc10(void)
{
	uint32_t id;

	start_open();
	id = session_made(HAKIOS_IRIS_HEVC, 1280, 720);
	whole_stream(id, 1280, 720, 10, 1, 12);
	closed(id);
	id = session_made(HAKIOS_IRIS_HEVC, 638, 362);
	whole_stream(id, 638, 362, 8, 1, 6);
	closed(id);
}

static void
two_sessions(void)
{
	struct hakios_iris_receive r;
	uint32_t a, b;

	start_open();
	a = session_made(HAKIOS_IRIS_H264, 640, 480);
	b = session_made(HAKIOS_IRIS_HEVC, 1280, 720);
	CHECK(a != b, "%u %u", a, b);
	CHECK(given(a, 640, 480, 8, 1) == 0, "in the first");
	whole_stream(b, 1280, 720, 10, 1, 4);
	CHECK(event_of(a, &r, 1000) == 0 && r.tag == 1, "the first one's picture has waited");
	picture_right(a, &r, 640, 480, 8);
	whole_stream(a, 640, 480, 8, 2, 3);
	closed(a);
	closed(b);
}

/* another size in the middle: the old pictures first, then the new ones, every one of its own size */
static void
size_change(void)
{
	struct hakios_iris_receive r;
	uint32_t id, out = 1;

	start_open();
	id = session_made(HAKIOS_IRIS_H264, 1280, 720);
	CHECK(given(id, 1280, 720, 8, 1) == 0 && given(id, 1280, 720, 8, 2) == 0 && given(id, 1920, 1080, 8, 3) == 0, "in");
	while (out < 4 && event_of(id, &r, 1000) == 0) {
		CHECK((r.flags & HAKIOS_IRIS_DECODED) && r.tag == out, "%llu for %u, flags %u", (unsigned long long)r.tag, out, r.flags);
		picture_right(id, &r, out < 3 ? 1280 : 1920, out < 3 ? 720 : 1080, 8);
		out++;
	}
	CHECK(out == 4, "%u", out);
	whole_stream(id, 1920, 1080, 8, 4, 3);
	closed(id);
}

/* the unit collapses under an open session that rests, and comes back with its next picture */
static void
rests(void)
{
	uint32_t id;

	start_open();
	id = session_made(HAKIOS_IRIS_H264, 640, 480);
	whole_stream(id, 640, 480, 8, 1, 3);
	WAIT_FOR(!iris_core.powered, 4000);
	CHECK(fw_collapses != 0, "in good order");
	whole_stream(id, 640, 480, 8, 4, 3);
	CHECK(iris_recoveries == 0, "%u", iris_recoveries);
	closed(id);
}

/* the firmware goes quiet: the caller is told within bounded time, and the next session works */
static void
dies(void)
{
	struct hakios_iris_receive r;
	uint32_t id, before;

	start_open();
	id = session_made(HAKIOS_IRIS_H264, 640, 480);
	fw_silent_after = 2;
	for (uint32_t i = 1; i < 5; i++) {
		CHECK(given(id, 640, 480, 8, i) == 0, "in");
	}
	for (uint32_t i = 1; i < 3; i++) {
		CHECK(event_of(id, &r, 1000) == 0 && r.tag == i, "the good ones");
	}
	CHECK(event_of(id, &r, 300) == EAGAIN, "then nothing");
	before = iris_recoveries;
	closed(id);
	WAIT_FOR(iris_recoveries == before + 1, 3000);
	WAIT_FOR(!iris_core.powered, 1000);
	given_back(false);
	fw_silent_after = 0;
	fw_silent = false;
	id = session_made(HAKIOS_IRIS_H264, 640, 480);
	whole_stream(id, 640, 480, 8, 1, 3);
	closed(id);
}

/* a system error: both sessions end, what was decoded is still there, and three times are enough */
static void
error_and_given_up(void)
{
	struct hakios_iris_open o = { .codec = 0, .width = 640, .height = 480 };
	struct hakios_iris_receive r;

	start_open();
	for (unsigned round = 0; round < 3; round++) {
		uint32_t id = session_made(HAKIOS_IRIS_H264, 640, 480);
		int result;

		CHECK(given(id, 640, 480, 8, 1) == 0, "in");
		CHECK(event_of(id, &r, 1000) == 0 && r.tag == 1, "out");
		fw_error_next = true;
		CHECK(given(id, 640, 480, 8, 2) == 0, "in");
		result = event_of(id, &r, 1000);
		CHECK(result == EIO, "%d", result);
		CHECK(given(id, 640, 480, 8, 3) == EIO, "and stays so");
		closed(id);
		WAIT_FOR(iris_recoveries == round + 1, 3000);
		WAIT_FOR(!iris_core.powered, 1000);
		fw_silent = false;
	}
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_OPEN, &o) == ENXIO && told("left alone"), "given up");
	given_back(false);
}

static void
process_gone(void)
{
	uint32_t id;

	start_open();
	id = session_made(HAKIOS_IRIS_H264, 640, 480);
	CHECK(given(id, 640, 480, 8, 1) == 0, "in");
	fake_pid++;                                     /* (nobody has the old number any more) */
	CHECK(given(id, 640, 480, 8, 2) == EBADF, "not another's");
	WAIT_FOR(told("its process is gone"), 6000);
	WAIT_FOR(fw_sessions[0].id == 0, 1000);
}

/* the camera's wish for the same rails is not lowered when the unit goes off */
static void
camera_beside(void)
{
	(void)hakios_mm_vote(&hakios_mm_votes, HAKIOS_MM_MMCX, HAKIOS_MM_CAMERA, 320);
	(void)hakios_mm_vote(&hakios_mm_votes, HAKIOS_MM_MXC, HAKIOS_MM_CAMERA, 192);
	(void)hakios_mm_vote(&hakios_mm_votes, HAKIOS_MM_MM1_X, HAKIOS_MM_CAMERA, 700);
	(void)hakios_mm_vote(&hakios_mm_votes, HAKIOS_MM_MM1_Y, HAKIOS_MM_CAMERA, 900);
	start("iris=1 iris_rail_idle=64");
	WAIT_FOR(told("IT WORKS"), 9000);
	for (unsigned i = 0; i < vote_count; i++) {
		if (strcmp(names[votes[i].address / 0x1000 - 1], "mmcx.lvl") == 0) {
			CHECK(votes[i].data == 5, "mmcx never below the camera's: %u", votes[i].data);
		} else if (strcmp(names[votes[i].address / 0x1000 - 1], "MM1") == 0) {
			CHECK((votes[i].data >> 14 & 0x3fff) >= 700 && (votes[i].data & 0x3fff) >= 900, "MM1: %#x", votes[i].data);
		}
	}
	CHECK(last_vote("mxc.lvl") == 3, "mxc back to the camera's: %u", last_vote("mxc.lvl"));
	CHECK(last_vote("MM1") == (3u << 29 | 700u << 14 | 900), "MM1 too: %#x", last_vote("MM1"));
}

/* the callers' mistakes */
static void
wrong_calls(void)
{
	struct hakios_iris_open o = { .codec = 2, .width = 640, .height = 480 };
	struct hakios_iris_picture p = { 0 };
	struct hakios_iris_submit s = { 0 };
	struct hakios_iris_receive r;
	uint32_t ids[IRIS_SESSIONS], id;

	start_open();
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_OPEN, &o) == EINVAL, "a codec there is not");
	o.codec = 0;
	o.width = 0xffffffff;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_OPEN, &o) == EINVAL, "a size there is not");
	o.width = 7680;
	o.height = 4320;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_OPEN, &o) == EINVAL, "8K: refused at once, not in the middle");
	o.height = 480;
	CHECK(fake_dev_ioctl(NODE, _IO('i', 99), &o) == ENOTTY, "a call there is not");
	for (unsigned i = 0; i < IRIS_SESSIONS; i++) {
		ids[i] = session_made(HAKIOS_IRIS_H264, 640, 480);
	}
	o.width = 640;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_OPEN, &o) == EMFILE, "one too many");
	id = ids[0];
	s.id = id;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_SUBMIT, &s) == EMSGSIZE, "nothing");
	s.bytes = 0x7fffffff;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_SUBMIT, &s) == EMSGSIZE, "too much");
	s.bytes = 100;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_SUBMIT, &s) == EFAULT, "from nowhere");
	CHECK(given(id, 640, 480, 8, 1) == 0 && event_of(id, &r, 1000) == 0, "still good");
	p.id = id;
	p.index = 0xffffffff;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_PICTURE, &p) == EINVAL, "no such picture");
	p.index = r.index;
	p.luma = p.chroma = 16;
	p.width = 640;
	p.height = 480;
	p.luma_stride = 639;
	p.chroma_stride = 640;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_PICTURE, &p) == EINVAL, "rows too short");
	p.luma = 0;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_PICTURE, &p) == 0, "not wanted");
	for (unsigned i = 0; i < IRIS_SESSIONS; i++) {
		closed(ids[i]);
	}
}

/* ---- the caller's side: iris_decoder.c */

static int
user_result(int result)
{
	errno = result < 0 ? ENOENT : result;
	return result == 0 ? 0 : -1;
}
static int user_open(const char *path) { return user_result(strcmp(path, "/dev/" NODE) == 0 ? fake_dev_open(NODE, 0) : -1) == 0 ? 77 : -1; }
static int user_ioctl(int fd, unsigned long command, void *data) { return user_result(fd == 77 ? fake_dev_ioctl(NODE, command, data) : EBADF); }
static int user_close(int fd) { return user_result(fd == 77 ? 0 : EBADF); }

/* the records of two streams, their parameter sets short, and what is to stand in front of a key frame for them */
static const uint8_t avcc[] = { 1, 100, 0, 40, 0xff, 0xe1, 0, 5, 0x67, 100, 0, 40, 0xac, 1, 0, 4, 0x68, 0xee, 0x3c, 0x80 };
static const uint8_t avcc_sets[] = { 0, 0, 0, 1, 0x67, 100, 0, 40, 0xac, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80 };
static const uint8_t hvcc[] = { 1, 2, 0x20, 0, 0, 0, 0xb0, 0, 0, 0, 0, 0, 120, 0xf0, 0, 0xfc, 0xfd, 0xfa, 0xfa, 0, 0, 0x0f, 3,
	0xa0, 0, 1, 0, 3, 0x40, 1, 0x0c, 0xa1, 0, 1, 0, 4, 0x42, 1, 1, 2, 0xa2, 0, 1, 0, 3, 0x44, 1, 0xc1 };
static const uint8_t hvcc_sets[] = { 0, 0, 0, 1, 0x40, 1, 0x0c, 0, 0, 0, 1, 0x42, 1, 1, 2, 0, 0, 0, 1, 0x44, 1, 0xc1 };
#define SAMPLE_MOST     64

/* a sample as a file has it: in a key frame's, a NAL unit that says so first, then the tests' picture (lengths of 4 bytes) */
static uint32_t
sample_made(uint8_t *out, bool hevc, bool key, uint32_t width, uint32_t height, uint32_t depth, uint32_t seed)
{
	struct coded c = { 0x01000000, CODED_MAGIC, width, height, depth, seed };
	uint32_t at = 0;

	if (key) {
		out[at++] = 0; out[at++] = 0; out[at++] = 0; out[at++] = 3;
		out[at++] = hevc ? 19 << 1 : 0x65; out[at++] = 1; out[at++] = 0x88;
	}
	out[at++] = 0; out[at++] = 0; out[at++] = 0; out[at++] = sizeof(c) - 4;
	memcpy(out + at, (uint8_t *)&c + 4, sizeof(c) - 4);
	return at + sizeof(c) - 4;
}

/* a picture of the decoder's taken, and looked at */
static void
sample_picture_right(struct iris_decoder *d, const struct iris_event *e, uint32_t width, uint32_t height, uint32_t depth, uint32_t seed)
{
	uint32_t sample = depth == 10 ? 2 : 1, stride = width * sample + 64, wrong = 0;
	uint8_t *planes = malloc(stride * height * 3 / 2);

	CHECK(e->width == width && e->height == height && e->depth == depth, "%ux%u of %u bits", e->width, e->height, e->depth);
	CHECK(iris_decoder_picture(d, e, planes, stride, planes + stride * height, stride) == IRIS_DONE, "%s", iris_decoder_why(d));
	for (uint32_t row = 0; row < height * 3 / 2; row++) {
		for (uint32_t x = 0; x < width; x++) {
			uint16_t v = 0;

			memcpy(&v, planes + stride * row + x * sample, sample);
			wrong += v != sample_of(seed, x, row >= height ? row - height : row, row >= height, depth);
		}
	}
	CHECK(wrong == 0, "%u samples of picture %u", wrong, seed);
	free(planes);
}

/* `count' samples, a key frame every fifth, every picture out in order with its frame's own number, and a drain */
static void
sample_stream(struct iris_decoder *d, bool hevc, uint32_t width, uint32_t height, uint32_t depth, uint32_t from, uint32_t count, bool first)
{
	const uint8_t *sets = hevc ? hvcc_sets : avcc_sets;
	uint32_t sets_bytes = hevc ? sizeof(hvcc_sets) : sizeof(avcc_sets), in = from, out = from, later = 0;
	uint8_t bytes[SAMPLE_MOST];
	struct iris_event e;
	int r;

#define FRAME_OF(n)     ((int64_t)1000 - 7 * (int64_t)((n) / 2))      /* (two at a time have the same: a caller's numbers are its own) */
	while (in < from + count) {
		bool key = in % 5 == 1, sets_too = key || (first && in == from);

		CHECK(iris_decoder_prepare(d, bytes, sample_made(bytes, hevc, key, width, height, depth, in)) == IRIS_DONE, "%s", iris_decoder_why(d));
		CHECK(d->ready_size == (sets_too ? sets_bytes : 0) + (key ? 7 : 0) + sizeof(struct coded), "%zu", d->ready_size);
		CHECK(!sets_too || memcmp(d->ready, sets, sets_bytes) == 0, "the parameter sets in front of sample %u", in);
		for (unsigned tries = 0; (r = iris_decoder_submit(d, FRAME_OF(in), 5)) == IRIS_LATER && tries < 1000; tries++) {
			later++;
			while (iris_decoder_receive(d, &e, 5) == IRIS_DONE) {
				CHECK((e.flags & HAKIOS_IRIS_DECODED) && e.frame == FRAME_OF(out), "frame %lld for %u", (long long)e.frame, out);
				sample_picture_right(d, &e, width, height, depth, out++);
			}
		}
		CHECK(r == IRIS_DONE, "%d: %s", r, iris_decoder_why(d));
		if (r != IRIS_DONE) {
			return;
		}
		in++;
	}
	CHECK(count < 20 || later != 0, "the unit was full at times");
	CHECK(iris_decoder_drain(d) == IRIS_DONE, "%s", iris_decoder_why(d));
	while ((r = iris_decoder_receive(d, &e, 1000)) == IRIS_DONE && !(e.flags & HAKIOS_IRIS_LAST)) {
		CHECK((e.flags & HAKIOS_IRIS_DECODED) && e.frame == FRAME_OF(out), "frame %lld for %u", (long long)e.frame, out);
		sample_picture_right(d, &e, width, height, depth, out++);
	}
	CHECK(r == IRIS_DONE && out == from + count, "the end: %d after %u", r, out - from);
}

static void
sample_streams(void)
{
	struct iris_decoder *d;
	char why[96];

	start_open();
	CHECK((d = iris_decoder_open(false, 1280, 720, avcc, sizeof(avcc), why)) != NULL, "%s", why);
	sample_stream(d, false, 1280, 720, 8, 1, 90, true);             /* (more than TAGS) */
	CHECK(fw_front_bytes == 0, "the last was no key frame: %u", fw_front_bytes);
	sample_stream(d, false, 1280, 720, 8, 93, 1, true);             /* (after a drain: the sets again, key frame or not) */
	CHECK(fw_front_bytes == sizeof(avcc_sets) && memcmp(fw_front, avcc_sets, sizeof(avcc_sets)) == 0, "as the unit has it: %u", fw_front_bytes);
	iris_decoder_close(d);
	CHECK((d = iris_decoder_open(true, 640, 480, hvcc, sizeof(hvcc), why)) != NULL, "%s", why);
	sample_stream(d, true, 640, 480, 10, 1, 21, true);
	CHECK(fw_front_bytes == sizeof(hvcc_sets) + 7 && memcmp(fw_front, hvcc_sets, sizeof(hvcc_sets)) == 0, "as the unit has it: %u",
	    fw_front_bytes);
	iris_decoder_close(d);
	CHECK(iris_recoveries == 0, "%u", iris_recoveries);
}

/* every way to have no decoder says so, and one that breaks says so once and for all */
static void
sample_fails(void)
{
	struct iris_decoder *d;
	struct iris_event e;
	uint8_t bytes[SAMPLE_MOST], *large;
	uint32_t n;
	char why[96];

	CHECK(iris_decoder_open(false, 640, 480, avcc, sizeof(avcc), why) == NULL && strstr(why, "/dev/hakios-iris: No such") != NULL, "%s", why);
	start_open();
	CHECK(iris_decoder_open(false, 7680, 4320, avcc, sizeof(avcc), why) == NULL && strstr(why, "does not take it") != NULL, "%s", why);
	CHECK(iris_decoder_open(false, 640, 480, avcc, 9, why) == NULL && strstr(why, "no parameter sets") != NULL, "%s", why);
	CHECK(iris_decoder_open(true, 640, 480, NULL, 0, why) == NULL && strstr(why, "no parameter sets") != NULL, "%s", why);
	CHECK((d = iris_decoder_open(false, 640, 480, avcc, sizeof(avcc), why)) != NULL, "%s", why);
	large = calloc(1, d->input_bytes + 4);
	large[0] = (uint8_t)(d->input_bytes >> 24); large[1] = (uint8_t)(d->input_bytes >> 16); large[2] = (uint8_t)(d->input_bytes >> 8);
	large[3] = (uint8_t)d->input_bytes;
	CHECK(iris_decoder_prepare(d, large, d->input_bytes + 4) == IRIS_GONE && strstr(iris_decoder_why(d), "too large") != NULL, "%s",
	    iris_decoder_why(d));
	free(large);
	n = sample_made(bytes, false, true, 640, 480, 8, 1);
	CHECK(iris_decoder_prepare(d, bytes, n - 1) == IRIS_GONE && strstr(iris_decoder_why(d), "not one") != NULL, "%s", iris_decoder_why(d));
	CHECK(iris_decoder_prepare(d, bytes, n) == IRIS_DONE && iris_decoder_submit(d, 5, 100) == IRIS_DONE, "%s", iris_decoder_why(d));
	CHECK(iris_decoder_receive(d, &e, 1000) == IRIS_DONE && e.frame == 5, "%s", iris_decoder_why(d));
	CHECK(iris_decoder_picture(d, &e, bytes, 10, bytes, 10) == IRIS_GONE, "rows too short");
	CHECK(iris_decoder_picture(d, &e, NULL, 0, NULL, 0) == IRIS_GONE, "but given back");
	CHECK(iris_decoder_receive(d, &e, 20) == IRIS_LATER, "nothing more");
	fw_error_next = true;
	CHECK(iris_decoder_submit(d, 6, 100) == IRIS_DONE && iris_decoder_receive(d, &e, 2000) == IRIS_GONE, "the unit broke");
	CHECK(iris_decoder_submit(d, 7, 100) == IRIS_GONE && iris_decoder_why(d)[0] != 0 && iris_decoder_drain(d) == IRIS_GONE, "and stays so");
	iris_decoder_close(d);
	WAIT_FOR(iris_recoveries == 1, 3000);
}

/* ---- the encoder: iris_encoder.c over the driver */

static struct iris_encoder *
encoder_made(bool hevc, uint32_t width, uint32_t height, uint32_t gop)
{
	struct iris_encoder_want want = { .hevc = hevc, .width = width, .height = height, .fps = 60, .bitrate = 8000000, .gop = gop };
	char why[96];
	struct iris_encoder *e = iris_encoder_open(&want, why);

	CHECK(e != NULL, "%s", why);
	return e;
}

/* a picture whose every sample follows from its time, in rows longer than it */
static int
encoder_given(struct iris_encoder *e, uint32_t width, uint32_t height, uint32_t seed, bool key, unsigned ms)
{
	uint32_t stride = width + 66;
	uint8_t *planes = malloc(stride * height / 2 * 3);
	int result;

	memset(planes, GUARD, stride * height / 2 * 3);
	for (uint32_t row = 0; row < height / 2 * 3; row++) {
		for (uint32_t x = 0; x < width; x++) {
			planes[row * stride + x] = (uint8_t)sample_of(seed, x, row >= height ? row - height : row, row >= height, 8);
		}
	}
	result = iris_encoder_submit(e, planes, stride, planes + stride * height, stride, seed, key, 1000 + seed, ms);
	CHECK(result != IRIS_GONE, "%s", iris_encoder_why(e));
	free(planes);
	return result;
}

/* the next coded picture is that one, whole, a key frame or not, its parameter sets in front */
static void
encoder_gives(struct iris_encoder *e, bool hevc, uint32_t seed, bool key)
{
	struct iris_coded c;
	const uint8_t *at, *nal;
	uint32_t n, sets = 0, slices = 0, picture;
	int result = iris_encoder_coded(e, &c, 1000);

	CHECK(result == IRIS_DONE && c.data != NULL && !c.last && c.frame == 1000 + seed && c.key == key, "%d: frame %lld for %u, key %d", result,
	    (long long)c.frame, seed, c.key);
	if (result != IRIS_DONE || c.data == NULL) {
		return;
	}
	for (at = c.data; iris_next_nal(&at, c.data + c.bytes, &nal, &n);) {
		const uint8_t *set = coded_sets[hevc][sets];

		if (sets < (hevc ? 3 : 2) && key) {
			CHECK(n == set[0] && memcmp(nal, set + 1, n) == 0, "parameter set %u: %u bytes", sets, n);
			sets++;
			continue;
		}
		slices++;
		memcpy(&picture, nal + 2, 4);
		CHECK(n == 6 && picture == (seed | 0x80808080), "slice of %#x", picture);
	}
	CHECK(slices == 1 && sets == (key ? hevc ? 3 : 2 : 0), "%u slices, %u sets", slices, sets);
}

static void
start_encodes(const char *args)
{
	start(args);
	WAIT_FOR(told("/dev/hakios-iris is there"), 9000);
}

/* a stream: key frames where they are due and where one is asked for, the end, and on after it */
static void
encoder_stream(bool hevc, uint32_t width, uint32_t height)
{
	struct iris_encoder *e = encoder_made(hevc, width, height, 5);
	struct iris_coded c;
	uint32_t since = 5, out = 1;
	bool keys[32] = { 0 };

	if (e == NULL) {
		return;
	}
	CHECK(fw_sessions[0].gop == 4 && fw_sessions[0].bitrate == 8000000 && fw_sessions[0].raw == (width << 16 | height), "told: %u %u",
	    fw_sessions[0].gop, fw_sessions[0].bitrate);
	CHECK(iris_encoder_coded(e, &c, 5) == IRIS_LATER, "nothing yet");
	for (uint32_t i = 1; i <= 14; i++) {
		keys[i] = i == 8 || since >= 5;
		since = keys[i] ? 1 : since + 1;
		if (i == 6) {
			CHECK(iris_encoder_set(e, 3000000, 0) == IRIS_DONE, "%s", iris_encoder_why(e));
			CHECK(fw_sessions[0].bitrate == 3000000 && fw_sessions[0].gop == 4, "%u", fw_sessions[0].bitrate);
		}
		while (encoder_given(e, width, height, i, i == 8, i - out >= 3 ? 1000 : 0) == IRIS_LATER) {
			encoder_gives(e, hevc, out, keys[out]);
			out++;
		}
		if (i % 4 == 0) {
			encoder_gives(e, hevc, out, keys[out]);
			out++;
		}
	}
	CHECK(iris_encoder_drain(e) == IRIS_DONE, "%s", iris_encoder_why(e));
	while (out <= 14) {
		encoder_gives(e, hevc, out, keys[out]);
		out++;
	}
	CHECK(iris_encoder_coded(e, &c, 1000) == IRIS_DONE && c.last && c.data == NULL, "the end");
	CHECK(encoder_given(e, width, height, 15, true, 1000) == IRIS_DONE, "and on");
	encoder_gives(e, hevc, 15, true);
	fw_skip_next = true;
	CHECK(encoder_given(e, width, height, 16, false, 1000) == IRIS_DONE && encoder_given(e, width, height, 17, false, 1000) == IRIS_DONE, "in");
	CHECK(iris_encoder_coded(e, &c, 1000) == IRIS_DONE && c.data == NULL && !c.last && c.frame == 1016, "nothing made of it");
	encoder_gives(e, hevc, 17, false);
	/* (times that do not grow are made to) */
	CHECK(e->last_tag == 17, "%llu", (unsigned long long)e->last_tag);
	iris_encoder_close(e);
	CHECK(fw_sessions[0].id == 0, "closed in the unit too");
}

static void
encodes_h264(void)
{
	struct iris_encoder_want want = { .hevc = true, .width = 1920, .height = 1080, .fps = 30, .bitrate = 8000000, .gop = 30 };
	char why[96];

	start_encodes("iris=2 iris_enc=1");
	CHECK(iris_encoder_level() == 1, "%u", iris_encoder_level());
	CHECK(iris_encoder_open(&want, why) == NULL && strstr(why, "does not take it") != NULL, "HEVC wants iris_enc=2: %s", why);
	encoder_stream(false, 1206, 2622);              /* the screen's */
	encoder_stream(false, 640, 360);
	WAIT_FOR(!iris_core.powered, 4000);
	lck_mtx_lock(&iris_lock);
	CHECK(dma_total == 0 && kept == NULL, "all of its memory back: %llu", (unsigned long long)dma_total);
	lck_mtx_unlock(&iris_lock);
}

static void
encodes_hevc(void)
{
	start_encodes("iris=2 iris_enc=2");
	CHECK(iris_encoder_level() == 2, "%u", iris_encoder_level());
	encoder_stream(true, 1920, 1080);
}

/* beside a decoder */
static void
encodes_beside(void)
{
	struct iris_encoder *e;
	uint32_t id;

	start_encodes("iris=2 iris_enc=1");
	id = session_made(HAKIOS_IRIS_HEVC, 1280, 720);
	e = encoder_made(false, 1280, 720, 30);
	for (uint32_t i = 1; i < 4; i++) {
		CHECK(encoder_given(e, 1280, 720, i, false, 500) == IRIS_DONE, "in");
		whole_stream(id, 1280, 720, 10, 10 * i, 3);
		encoder_gives(e, false, i, i == 1);
	}
	closed(id);
	CHECK(encoder_given(e, 1280, 720, 4, false, 500) == IRIS_DONE, "in");
	encoder_gives(e, false, 4, false);
	iris_encoder_close(e);
}

/* without the boot-arg: nothing of it is there */
static void
encodes_off(void)
{
	struct hakios_iris_encode_open o = { .width = 640, .height = 480, .fps = 30, .bitrate = 1000000, .gop = 30 };

	CHECK(iris_encoder_level() == 0, "no node");
	start_encodes("iris=2");
	CHECK(iris_encoder_level() == 0 && fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE_OPEN, &o) == ENODEV, "off");
}

static void
encodes_fails(void)
{
	struct iris_encoder *e;
	struct iris_coded c;

	start_encodes("iris=2 iris_enc=1");
	e = encoder_made(false, 640, 480, 30);
	CHECK(encoder_given(e, 640, 480, 1, false, 500) == IRIS_DONE, "in");
	encoder_gives(e, false, 1, true);
	fw_error_next = true;
	CHECK(encoder_given(e, 640, 480, 2, false, 500) == IRIS_DONE, "in");
	CHECK(iris_encoder_coded(e, &c, 2000) == IRIS_GONE && iris_encoder_why(e)[0] != 0, "the unit broke");
	CHECK(iris_encoder_drain(e) == IRIS_GONE && iris_encoder_set(e, 1000000, 0) == IRIS_GONE, "and stays so");
	iris_encoder_close(e);
	WAIT_FOR(iris_recoveries == 1, 3000);
	WAIT_FOR(!iris_core.powered, 1000);
	fw_silent = false;
	e = encoder_made(false, 640, 480, 30);          /* the next session is a good one */
	CHECK(encoder_given(e, 640, 480, 1, false, 500) == IRIS_DONE, "in");
	encoder_gives(e, false, 1, true);
	fw_silent_after = fw_pictures;
	CHECK(encoder_given(e, 640, 480, 2, false, 500) == IRIS_DONE && iris_encoder_coded(e, &c, 100) == IRIS_LATER, "it says nothing more");
	iris_encoder_close(e);
	WAIT_FOR(iris_recoveries == 2, 3000);
}

static void
encodes_wrong_calls(void)
{
	static const struct hakios_iris_encode_open good = { .width = 640, .height = 480, .fps = 30, .bitrate = 1000000, .gop = 30 };
	struct hakios_iris_encode_open o;
	struct hakios_iris_encode s = { 0 };
	struct hakios_iris_coded r = { 0 };
	struct hakios_iris_encode_set set = { 0 };
	struct hakios_iris_submit in = { 0 };
	uint8_t *planes = calloc(1, 640 * 480 * 2), out[4096];
	uint32_t decoder;

	start_encodes("iris=2 iris_enc=2");
#define REFUSED(field, value)   o = good; o.field = (value); \
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE_OPEN, &o) == EINVAL, #field " " #value)
	REFUSED(codec, 2);
	REFUSED(width, 126);
	REFUSED(width, 641);
	REFUSED(height, 8194);
	REFUSED(width, 0xfffffffe);
	REFUSED(fps, 0);
	REFUSED(fps, 1000);
	REFUSED(bitrate, 0);
	REFUSED(bitrate, 0xffffffff);
	REFUSED(gop, 0);
	REFUSED(profile, 110);
	o = good;
	o.width = 7680;
	o.height = 4320;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE_OPEN, &o) == EINVAL, "8K");
	CHECK(fw_boots == 1, "none of them starts the unit: %u", fw_boots);
	o = good;
	o.profile = 66;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE_OPEN, &o) == 0 && o.output_bytes >= 640 * 480, "baseline: %u bytes", o.output_bytes);
	decoder = session_made(HAKIOS_IRIS_H264, 640, 480);
	s.id = r.id = set.id = in.id = o.id;
	in.data = (uintptr_t)planes;
	in.bytes = 100;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_SUBMIT, &in) == EINVAL, "an encoder is no decoder");
	s.luma = s.chroma = (uintptr_t)planes;
	s.luma_stride = s.chroma_stride = 640;
	s.id = decoder;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE, &s) == EINVAL, "nor the other way round");
	s.id = o.id;
	s.luma_stride = 639;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE, &s) == EINVAL, "rows too short");
	s.luma_stride = 640;
	s.chroma = 0;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE, &s) == EINVAL, "no colours");
	set.bitrate = 1;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE_SET, &set) == EINVAL, "a bit a second");
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_CODED, &r) == EAGAIN, "nothing");
	/* a real one, and first too little room for it */
	for (uint32_t row = 0; row < 720; row++) {
		for (uint32_t x = 0; x < 640; x++) {
			planes[row * 640 + x] = (uint8_t)sample_of(7, x, row >= 480 ? row - 480 : row, row >= 480, 8);
		}
	}
	s.chroma = (uintptr_t)planes + 640 * 480;
	s.tag = 7;
	s.timeout_ms = r.timeout_ms = 1000;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_ENCODE, &s) == 0, "in");
	r.data = (uintptr_t)out;
	r.capacity = 5;
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_CODED, &r) == EMSGSIZE, "too little room");
	r.capacity = sizeof(out);
	CHECK(fake_dev_ioctl(NODE, HAKIOS_IRIS_CODED, &r) == 0 && r.bytes == 25 && r.flags == HAKIOS_IRIS_KEY && r.tag == 7, "still there: %u, %#x",
	    r.bytes, r.flags);
	closed(decoder);
	closed(o.id);
	free(planes);
}

/* a coded picture taken apart, and HEVC's record */
static void
encodes_parts(void)
{
	static const uint8_t stream[] = { 9, 0, 0, 0, 1, 0x67, 1, 0, 0, 3, 0, 0, 0, 1, 0x68, 0, 0, 1, 0, 0, 1, 0x65, 0, 1, 2, 0, 0 };
	static const uint32_t lengths[] = { 5, 1, 4 };
	static const uint8_t kinds[] = { 0x67, 0x68, 0x65 };
	const uint8_t *at = stream, *nal, (*sets)[24] = coded_sets[1];
	uint8_t record[128], noise[64];
	uint32_t n, i = 0;

	while (iris_next_nal(&at, stream + sizeof(stream), &nal, &n)) {
		CHECK(i < 3 && n == lengths[i] && nal[0] == kinds[i], "unit %u: %#x, %u bytes", i, nal[0], n);
		i++;
	}
	CHECK(i == 3, "%u units", i);
	n = iris_hevc_record(sets[0] + 1, sets[0][0], sets[1] + 1, sets[1][0], sets[2] + 1, sets[2][0], record, sizeof(record));
	CHECK(n == 23 + 15 + 5 + 18 + 4 && record[0] == 1 && record[1] == 1 && record[2] == 0x60 && record[6] == 0xb0 && record[12] == 123 &&
	    record[21] == 0x0f && record[22] == 3, "%u bytes, level %u", n, record[12]);
	CHECK(parameter_sets(true, record, n, NULL) == 3 * 4 + 5 + 18 + 4, "and read again");
	CHECK(iris_hevc_record(sets[0] + 1, sets[0][0], sets[1] + 1, sets[1][0], sets[2] + 1, sets[2][0], record, n - 1) == 0, "too little room");
	CHECK(iris_hevc_record(sets[0] + 1, sets[0][0], sets[1] + 1, 10, sets[2] + 1, sets[2][0], record, sizeof(record)) == 0, "cut short");
	srandom(2);
	for (unsigned round = 0; round < 200000; round++) {
		uint32_t size = (uint32_t)random() % (sizeof(noise) + 1), sum = 0;
		uint8_t *copy = malloc(size);

		for (uint32_t k = 0; k < size; k++) {
			copy[k] = (uint8_t)(random() % 4 == 0 ? 2 : random() % 2);
		}
		for (at = copy; iris_next_nal(&at, copy + size, &nal, &n);) {
			CHECK(nal >= copy + 3 && nal + n <= copy + size && n != 0 && nal[n - 1] != 0, "inside");
			sum += 3 + n;
		}
		CHECK(sum <= size, "%u of %u", sum, size);
		free(copy);
	}
}

/* what an encoder's session takes of memory, and that a picture on its side needs no less than its height asks for */
static void
encodes_sizes(void)
{
	static const struct { uint32_t w, h; } list[] = { { 1920, 1080 }, { 1080, 1920 }, { 1206, 2622 }, { 3840, 2160 }, { 2160, 3840 }, { 4096, 2304 } };
	static const enum qcom_iris_buffer inner[] = { QcomIrisBufBin, QcomIrisBufComv, QcomIrisBufNonComv, QcomIrisBufLine, QcomIrisBufScratch2,
		QcomIrisBufArp, QcomIrisBufVpss };

	for (unsigned hevc = 0; hevc < 2; hevc++) {
		for (unsigned i = 0; i < COUNT(list); i++) {
			uint32_t block = hevc ? 32 : 16;
			struct qcom_iris_buffer_query q = { .encoder = true, .codec = hevc ? QcomIrisCodecHevc : QcomIrisCodecH264,
				.src_width = (list[i].w + 127) & ~127u, .src_height = (list[i].h + 31) & ~31u, .crop_width = list[i].w, .crop_height = list[i].h,
				.dst_width = (list[i].w + block - 1) & ~(block - 1), .dst_height = (list[i].h + block - 1) & ~(block - 1), .num_vpp_pipe = 2,
				.max_mbpf = 8192 * 4352 / 256, .frame_rc = 1, .stage = 2 };
			uint64_t all = (uint64_t)qcom_iris_buffer_size(&q, QcomIrisBufInput) * IRIS_INPUTS +
			    (uint64_t)qcom_iris_buffer_size(&q, QcomIrisBufOutput) * IRIS_CODED;
			uint32_t left = size_vpss_line_buf_vpu33(2, q.dst_height, q.dst_width);

			CHECK(qcom_iris_buffer_size(&q, QcomIrisBufInput) >= q.src_width * q.src_height / 2 * 3, "a picture");
			CHECK(qcom_iris_buffer_size(&q, QcomIrisBufLine) > left, "the scaler's lines: %u of %u", left, qcom_iris_buffer_size(&q, QcomIrisBufLine));
			fprintf(stderr, "  %s %4ux%4u:", hevc ? "HEVC " : "H.264", list[i].w, list[i].h);
			for (unsigned k = 0; k < COUNT(inner); k++) {
				uint32_t bytes = qcom_iris_buffer_size(&q, inner[k]), count = qcom_iris_buffer_count(&q, inner[k]);

				all += (uint64_t)bytes * count;
				fprintf(stderr, " %u:%uKx%u", inner[k], bytes >> 10, count);
			}
			fprintf(stderr, "; %llu MB\n", (unsigned long long)all >> 20);
			CHECK(all < IRIS_DMA_MOST / 2, "%llu MB", (unsigned long long)all >> 20);
		}
	}
}

static bool one_waited(void *context, int64_t frame) { return frame == *(int64_t *)context; }

/* records and samples cut short or damaged stay inside their memory (the sanitizers), and the history */
static void
sample_parts(void)
{
	struct iris_history h = { 0 };
	int64_t waited = 3;
	uint8_t out[256], sample[SAMPLE_MOST];

	CHECK(parameter_sets(false, avcc, sizeof(avcc), out) == sizeof(avcc_sets) && memcmp(out, avcc_sets, sizeof(avcc_sets)) == 0, "avcC");
	CHECK(parameter_sets(true, hvcc, sizeof(hvcc), out) == sizeof(hvcc_sets) && memcmp(out, hvcc_sets, sizeof(hvcc_sets)) == 0, "hvcC");
	CHECK(iris_record_length_size(false, avcc, sizeof(avcc)) == 4 && iris_record_length_size(true, hvcc, sizeof(hvcc)) == 4, "lengths");
	srandom(1);
	for (unsigned round = 0; round < 60000; round++) {
		bool hevc = round & 1;
		size_t whole = hevc ? sizeof(hvcc) : sizeof(avcc), size = (size_t)random() % (whole + 1), bytes;
		uint8_t *record = malloc(size), *sets;
		struct iris_decoder d = { .hevc = hevc, .length_size = 1u << random() % 3, .sets = sample, .sets_size = 5, .input_bytes = 1 << 20,
			.sets_next = round & 2 };

		memcpy(record, hevc ? hvcc : avcc, size);
		for (unsigned i = (unsigned)random() % 4; i > 0 && size != 0; i--) {
			record[(size_t)random() % size] = (uint8_t)random();
		}
		(void)iris_record_length_size(hevc, record, size);
		if ((bytes = parameter_sets(hevc, record, size, NULL)) != 0) {
			sets = malloc(bytes);
			CHECK(parameter_sets(hevc, record, size, sets) == bytes, "counted and written alike");
			free(sets);
		}
		/* the same bytes, and small ones, as a sample */
		(void)iris_decoder_prepare(&d, record, size);
		for (size_t i = 0; i < size; i++) {
			record[i] = (uint8_t)(random() % 4);
		}
		(void)iris_decoder_prepare(&d, record, size);
		(void)iris_sample_is_key(hevc, d.length_size, record, size);
		free(d.ready);
		free(record);
	}
	CHECK(iris_sample_is_key(false, 4, sample, sample_made(sample, false, true, 64, 64, 8, 1)), "H.264 IDR");
	CHECK(!iris_sample_is_key(false, 4, sample, sample_made(sample, false, false, 64, 64, 8, 1)), "not one");
	CHECK(iris_sample_is_key(true, 4, sample, sample_made(sample, true, true, 64, 64, 8, 1)), "HEVC IDR");
	CHECK(!iris_sample_is_key(true, 4, sample, sample_made(sample, true, false, 64, 64, 8, 1)), "not one");

	iris_history_add(&h, malloc(10), 10, 0, false);
	CHECK(h.count == 0 && !h.whole, "nothing before the first key frame");
	for (int64_t i = 1; i <= 8; i++) {
		iris_history_add(&h, malloc(10), 10, i, i == 1 || i == 5 || i == 7);
	}
	iris_history_trim(&h, one_waited, &waited);
	CHECK(h.count == 8 && h.bytes == 80, "a picture between the first two key frames is still to come: %u", h.count);
	waited = 8;
	iris_history_trim(&h, one_waited, &waited);
	CHECK(h.count == 2 && h.bytes == 20 && h.sample[0].frame == 7 && h.sample[0].key, "from the last key frame on: %u", h.count);
	for (unsigned i = 0; i < IRIS_KEPT_MOST - 2; i++) {
		iris_history_add(&h, malloc(1), 1, 9, false);
	}
	CHECK(h.count == IRIS_KEPT_MOST && h.whole, "%u", h.count);
	iris_history_add(&h, malloc(1), 1, 9, false);
	CHECK(h.count == 0 && h.bytes == 0 && !h.whole, "too many: empty until the next key frame");
	iris_history_add(&h, malloc(1), IRIS_KEPT_BYTES, 10, true);     /* (its size is only counted) */
	CHECK(h.count == 1, "as large as can be");
	iris_history_add(&h, malloc(1), 1, 11, true);
	CHECK(h.count == 1 && h.bytes == 1 && h.sample[0].frame == 11, "a key frame begins it anew");
	iris_history_clear(&h);
	CHECK(h.sample == NULL && h.count == 0, "gone");
}

/* ---- the parts that need no unit */

static void
firmware_files(void)
{
	static uint8_t good[2][sizeof(file)], bad[sizeof(file)];
	struct iris_firmware fw;
	unsigned random = 1, taken = 0;

	for (unsigned wide = 0; wide < 2; wide++) {
		const char *wrong;

		file_made(good[wide], wide);
		wrong = iris_firmware_parse(good[wide], sizeof(file), IRIS_CARVEOUT, 0x800000, &fw);
		CHECK(wrong == NULL && fw.count == 2 && fw.header_bytes == 0x1000 && fw.hash_offset == 0x1000 && fw.hash_bytes == 0x1000 && fw.relocatable &&
		    fw.span == 0x5000 && fw.segment[1].at == 0x1000 && fw.segment[1].bytes == 0x4000 && fw.segment[1].file_bytes == 0x1100, "%s", wrong);
		CHECK(iris_firmware_parse(good[wide], sizeof(file), IRIS_CARVEOUT, 0x4000, &fw) != NULL, "a room too small");
		CHECK(iris_firmware_parse(good[wide], 0x4000, IRIS_CARVEOUT, 0x800000, &fw) != NULL, "a file cut short");
	}
	/* whatever a damaged file says, no piece of it lies outside the file or the memory */
	for (unsigned round = 0; round < 200000; round++) {
		unsigned wide = round & 1;

		memcpy(bad, good[wide], 0x200);
		for (unsigned n = 0; n < 1 + round % 3; n++) {
			random = random * 1103515245 + 12345;
			bad[(random >> 8) % 0x130] = (uint8_t)(random >> 20);
		}
		if (iris_firmware_parse(bad, sizeof(file), IRIS_CARVEOUT, 0x800000, &fw) == NULL) {
			taken++;
			CHECK(fw.header_bytes <= sizeof(file) && (uint64_t)fw.hash_offset + fw.hash_bytes <= sizeof(file) && fw.count <= IRIS_FW_SEGMENTS,
			    "round %u", round);
			for (unsigned i = 0; i < fw.count; i++) {
				CHECK((uint64_t)fw.segment[i].file + fw.segment[i].file_bytes <= sizeof(file) &&
				    (uint64_t)fw.segment[i].at + fw.segment[i].bytes <= 0x800000 && fw.segment[i].file_bytes <= fw.segment[i].bytes, "round %u", round);
			}
		}
	}
	CHECK(taken > 1000, "%u", taken);
}

static void
messages(void)
{
	static uint8_t memory[QCOM_IRIS_QUEUE_BYTES + 4096] __attribute__((aligned(4096)));
	uint8_t buffer[512], bad[4096], got[4096];
	uint32_t header = 0, packet = 0, n, random = 7;
	struct qcom_iris_queues q = { memory, 0x40000000 };
	struct qcom_iris_queue_table *t = (struct qcom_iris_queue_table *)memory;
	const struct qcom_iris_hfi_packet *p;
	unsigned sent = 0;

	qcom_iris_queues_init(&q, (volatile uint32_t *)(memory + QCOM_IRIS_QUEUE_BYTES));
	CHECK(t->num_q == 3 && t->q_hdr[1].start_addr == 0x40000000 + 456 + (1u << 20) && t->q_hdr[1].q_size == 1u << 18 &&
	    *(uint32_t *)(memory + QCOM_IRIS_QUEUE_BYTES) == 4096, "Linux's table");
	n = qcom_iris_system_init(buffer, sizeof(buffer), &header, &packet);
	CHECK(qcom_iris_hfi_valid(buffer, n), "SYS_INIT");
	p = qcom_iris_hfi_next(buffer, NULL);
	CHECK(p->type == HFI_CMD_INIT && p->flags == (HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE),
	    "first the command: %#x %#x", p->type, p->flags);
	/* the queue filled to its end and read round it, nothing lost and nothing overwritten */
	for (unsigned round = 0; round < 3; round++) {
		while (qcom_iris_queue_write(&q, buffer, n) == 0) {
			sent++;
		}
		CHECK(sent * n > (1u << 20) - 2 * n, "%u of %u bytes", sent, n);
		t->q_hdr[1].read_idx = t->q_hdr[0].read_idx;
		t->q_hdr[1].write_idx = t->q_hdr[0].write_idx;
		memcpy(memory + 456 + (1u << 20), memory + 456, 1u << 20);
		while (qcom_iris_queue_read(&q, QcomIrisMsgQ, got, sizeof(got)) == (int)n) {
			CHECK(memcmp(got, buffer, n) == 0, "as it was written");
			sent--;
		}
		CHECK(sent == 0, "%u lost", sent);
		t->q_hdr[0].read_idx = t->q_hdr[0].write_idx;
	}
	/* a message that is damaged: never read past its end (the sanitizer looks) */
	for (unsigned round = 0; round < 200000; round++) {
		struct qcom_iris_system_event e;
		uint8_t *exact = malloc(n);

		memcpy(bad, buffer, n);
		for (unsigned i = 0; i < 1 + round % 4; i++) {
			random = random * 1103515245 + 12345;
			bad[(random >> 8) % n] = (uint8_t)(random >> 20);
		}
		memcpy(exact, bad, n);
		if (qcom_iris_hfi_valid(exact, n)) {
			qcom_iris_system_handle(exact, &e);
		}
		free(exact);
	}
}

/*
 * The sizes of the buffers the driver gives the unit. The calculator is Linux's own file (iris_vpu_buffer.c, unchanged); here is what
 * can be said of its results from elsewhere: the pictures and the input worked by hand, the two persist buffers as the stock driver
 * of the same chip has them, the motion vectors as a real firmware summed them up, and that a stream's all fit into what the driver
 * may map (a 4K session has two sets of the input side's for a moment: iris_session.c, qcom_iris_decoder_start_output).
 */
static struct qcom_iris_buffer_query
stream_of(unsigned codec, uint32_t width, uint32_t height, bool ten, uint32_t least)
{
	uint32_t block = codec == QcomIrisCodecH264 ? 15 : 31;

	return (struct qcom_iris_buffer_query){ .codec = codec, .src_width = (width + block) & ~block, .src_height = (height + block) & ~block,
		.dst_width = (width + 127) & ~127u, .dst_height = (height + 31) & ~31u, .crop_width = width, .crop_height = height,
		.fw_min_count = least, .output_min_count = least, .num_vpp_pipe = 2, .ten_bit = ten, .max_mbpf = 8192 * 4352 / 256, .stage = 2 };
}

static void
sizes(void)
{
	static const struct { uint32_t w, h; } streams_[] = { { 640, 480 }, { 1920, 1080 }, { 3840, 2160 }, { 2160, 3840 }, { 4096, 2304 } };
	static const enum qcom_iris_buffer input_side[] = { QcomIrisBufBin, QcomIrisBufComv, QcomIrisBufNonComv, QcomIrisBufLine };
	struct qcom_iris_buffer_query q = stream_of(QcomIrisCodecHevc, 3840, 2160, false, 4);

	CHECK(qcom_iris_buffer_size(&q, QcomIrisBufComv) >= 0x1fe0000 && qcom_iris_buffer_size(&q, QcomIrisBufComv) < 0x1fe0000 + 4096, "%#x",
	    qcom_iris_buffer_size(&q, QcomIrisBufComv));
	CHECK(qcom_iris_buffer_size(&q, QcomIrisBufPersist) == 0xb3100, "HEVC persist: %#x", qcom_iris_buffer_size(&q, QcomIrisBufPersist));
	CHECK(qcom_iris_buffer_size(&q, QcomIrisBufInput) == 7077888, "%u", qcom_iris_buffer_size(&q, QcomIrisBufInput));
	q = stream_of(QcomIrisCodecH264, 1920, 1080, false, 4);
	CHECK(qcom_iris_buffer_size(&q, QcomIrisBufPersist) == 0xc5a00, "H.264 persist: %#x", qcom_iris_buffer_size(&q, QcomIrisBufPersist));
	CHECK(qcom_iris_buffer_size(&q, QcomIrisBufOutput) == 1920 * 1088 + 1920 * 544, "NV12: %u", qcom_iris_buffer_size(&q, QcomIrisBufOutput));
	q = stream_of(QcomIrisCodecHevc, 1920, 1080, true, 4);
	CHECK(qcom_iris_buffer_size(&q, QcomIrisBufOutput) == 3840 * 1088 + 3840 * 544, "P010: %u", qcom_iris_buffer_size(&q, QcomIrisBufOutput));
	for (unsigned codec = 0; codec < 2; codec++) {
		for (unsigned ten = 0; ten < 2; ten++) {
			for (unsigned i = 0; i < COUNT(streams_); i++) {
				uint64_t all, inner = 0;

				q = stream_of(codec, streams_[i].w, streams_[i].h, ten, 6);
				for (unsigned n = 0; n < COUNT(input_side); n++) {
					uint32_t bytes = qcom_iris_buffer_size(&q, input_side[n]), count = qcom_iris_buffer_count(&q, input_side[n]);

					CHECK(bytes != 0 && bytes <= 64u << 20 && count == 1, "codec %u type %u: %u x %u", codec, input_side[n], bytes, count);
					inner += round_page((uint64_t)bytes * count);
				}
				all = 2 * inner + (uint64_t)qcom_iris_buffer_size(&q, QcomIrisBufInput) * IRIS_INPUTS +
				    (uint64_t)qcom_iris_buffer_size(&q, QcomIrisBufOutput) * (6 + IRIS_SPARE) + qcom_iris_buffer_size(&q, QcomIrisBufPersist) +
				    (uint64_t)qcom_iris_buffer_size(&q, QcomIrisBufDpb) * qcom_iris_buffer_count(&q, QcomIrisBufDpb);
				CHECK(all < IRIS_DMA_MOST, "codec %u %ux%u: %llu MB", codec, streams_[i].w, streams_[i].h, (unsigned long long)all >> 20);
				fprintf(stderr, "  %s %2u bits %4ux%4u: bin %5u K, comv %5u K, non-comv %4u K, line %4u K, reference %5u K x %u, output %5u K; "
				    "at the most %llu MB\n", codec ? "HEVC " : "H.264", ten ? 10 : 8, streams_[i].w, streams_[i].h,
				    qcom_iris_buffer_size(&q, QcomIrisBufBin) >> 10, qcom_iris_buffer_size(&q, QcomIrisBufComv) >> 10,
				    qcom_iris_buffer_size(&q, QcomIrisBufNonComv) >> 10, qcom_iris_buffer_size(&q, QcomIrisBufLine) >> 10,
				    qcom_iris_buffer_size(&q, QcomIrisBufDpb) >> 10, qcom_iris_buffer_count(&q, QcomIrisBufDpb),
				    qcom_iris_buffer_size(&q, QcomIrisBufOutput) >> 10, (unsigned long long)all >> 20);
			}
		}
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "firmware_files", firmware_files }, { "messages", messages }, { "sizes", sizes }, { "off", off }, { "one_look", one_look },
		{ "wide_file", wide_file }, { "no_firmware", no_firmware }, { "bad_firmware", bad_firmware }, { "header_refused", header_refused },
		{ "trustzone_refuses", trustzone_refuses }, { "space_not_divided", space_not_divided }, { "touch_busy", touch_busy },
		{ "no_start", no_start }, { "no_answer", no_answer }, { "no_interrupt", no_interrupt }, { "dead_gcc", dead_gcc }, { "dead_xo", dead_xo },
		{ "dead_root", dead_root }, { "dead_pll", dead_pll }, { "dead_controller_domain", dead_controller_domain },
		{ "dead_controller_clock", dead_controller_clock }, { "dead_core_domain", dead_core_domain }, { "dead_core_clock", dead_core_clock },
		{ "dead_pipe_domain", dead_pipe_domain }, { "h264", decodes_h264 }, { "hevc10", hevc10 }, { "two_sessions", two_sessions },
		{ "size_change", size_change }, { "rests", rests }, { "dies", dies }, { "error_and_given_up", error_and_given_up },
		{ "process_gone", process_gone }, { "camera_beside", camera_beside }, { "wrong_calls", wrong_calls },
		{ "sample_parts", sample_parts }, { "sample_streams", sample_streams }, { "sample_fails", sample_fails },
		{ "encodes_parts", encodes_parts }, { "encodes_sizes", encodes_sizes }, { "encodes_off", encodes_off }, { "encodes_h264", encodes_h264 },
		{ "encodes_hevc", encodes_hevc }, { "encodes_beside", encodes_beside }, { "encodes_fails", encodes_fails },
		{ "encodes_wrong_calls", encodes_wrong_calls },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < COUNT(scenarios); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < COUNT(scenarios); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures_ ? "FAILED" : "ok");
			if (failures_ != 0 && getenv("IRIS_LOG") != NULL) {
				fprintf(stderr, "%s\n", text);
			}
			_exit(failures_ ? 1 : 0);       /* (the driver's thread still runs) */
		}
	}
	return 2;
}
