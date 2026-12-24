/*
 * /dev/hakios-iris: the hardware video decoder's sessions for the video toolbox (sys/board/iris.h has the calls; boot-arg iris=2,
 * iris_sm8850.c, which makes the node once the unit has worked).
 *
 * A session is UniXNU/QcomIris's decoder session (iris_session.c), driven the way that project's kernel/IrisMedia.cpp drives it
 * (openIris, streamOn, drain, resume, closeIris; commit d037ff989b174053979275f0cb444811fa397c86) and with Linux's order of things
 * (iris_vdec.c). The calls' shape -- a picture copied by the kernel to the caller's planes, sessions owned by a process and closed
 * when it is gone -- is GIT-LINCC/nx789j-hakios-ios26's sys/nx789j_iris.h and dev/nx789j_iris.c (commit
 * 2399474bf91ca7bde0b535b628e609440dfd3cf6), written anew here for this driver.
 *
 * The encoder's sessions (iris_enc=1: H.264; 2: HEVC too; 0, the default: none are opened) are the same thing with the ends the
 * other way round: pictures go in, coded ones come out. What they are told and in what order: Linux's iris_venc.c, as
 * UniXNU/QcomIris has it (iris_session.c; b42b99fd's corrections), and juniorWee/y700-gen5-macos's VideoEncSession.h, which has
 * coded on an SM8750.
 *
 * All of the state is under iris_lock. A session's buffers are only touched by the call that has it (`busy'), which may let the
 * lock go to copy or to sleep; the unit's callbacks only note what came, and what follows from it is done by the next call.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/board/iris.h>

#include "cache.h"
#include "iris_sm8850.h"
#include "log.h"
#include "time.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

extern uint64_t proc_uniqueid(proc_t p);

#define IRIS_SESSIONS   6
#define IRIS_INPUTS     4
#define IRIS_OUTPUTS    32
#define IRIS_CODED      6               /* an encoder's coded pictures: one being copied, the others the unit's */
#define IRIS_SPARE      3               /* pictures more than the firmware asks for: one being copied, two on their way */
#define IRIS_EVENTS     128
#define IRIS_MOST_PIXELS (4096ull * 2304)       /* more (8K) needs above a gigabyte of buffers: not in IRIS_DMA_MOST, so not begun */
#define IRIS_NO_PICTURE 0xffffffffu
#define IRIS_BITRATE_MOST 160000000u    /* what level 5.2 allows, the peak half more: no table of the levels here */
#define IRIS_WAIT_MOST  1000            /* ms any one call waits for the unit's next word */

/* whose a buffer is */
enum { OURS = 0, THE_UNITS, READY, THE_CALLERS };

struct iris_buffer {
	struct iris_dma *dma;
	unsigned whose;
	uint32_t offset, bytes;                 /* an encoder's output: where the coded picture lies in it */
};

struct iris_client {
	struct qcom_iris_session session;
	struct qcom_iris_session_ops ops;
	uint32_t id;
	int pid;
	uint64_t process;                       /* proc_uniqueid(): a pid is used again */
	bool busy, known, failed;               /* a call has it; the core knows the session; nothing more comes of it */
	bool outputs_on, draining, changed, changed_last;
	bool stopping;                          /* the pictures' buffers come back empty: no frames */
	uint64_t end_seen;                      /* the unit has said the drain is over, but not with a buffer: when (ms) */
	struct qcom_iris_stream_info said, now; /* the stream as last told, and as the pictures there are were made */
	struct iris_buffer input[IRIS_INPUTS], output[IRIS_OUTPUTS];
	unsigned outputs;
	uint32_t input_bytes, output_bytes;
	uint32_t width, height, stride, scanlines;      /* an encoder's pictures, and how they lie in its input buffers */
	struct {
		uint32_t index, flags;
		uint64_t tag;
	} event[IRIS_EVENTS];
	unsigned first, events;
	uint64_t taken, given;                  /* access units in, pictures out */
};

static struct iris_client *clients[IRIS_SESSIONS];
static uint32_t next_id = 1;
static uint64_t pictures;
static int major_number = -1;
static uint32_t encodes;                        /* iris_enc= */

/* ---- what the unit says ------------------------------------------------------------------------------------------ */

static void
event(struct iris_client *c, uint32_t index, uint32_t flags, uint64_t tag)
{
	unsigned at = (c->first + c->events) % IRIS_EVENTS;

	if (c->events == IRIS_EVENTS) {
		c->failed = true;
		return;
	}
	c->event[at].index = index;
	c->event[at].flags = flags;
	c->event[at].tag = tag;
	c->events++;
}

static int
on_send(__unused void *context, const void *message, uint32_t size)
{
	return qcom_iris_core_send(&iris_core, message, size);
}

static int
on_allocate(__unused void *context, uint32_t bytes, uint64_t *address, void **handle)
{
	struct iris_dma *dma = iris_dma_alloc(bytes);

	if (dma == NULL) {
		return -ENOMEM;
	}
	*address = dma->iova;
	*handle = dma;
	return 0;
}

static void
on_release(__unused void *context, void *handle)
{
	iris_dma_free(handle);
}

/* the answer to a close or a stop: a second at most, and a unit that owes it is stopped */
static bool
on_wait(__unused void *context, struct qcom_iris_session *session, unsigned milliseconds)
{
	uint64_t until = iris_now_ms() + milliseconds;

	while (!session->responded && iris_unit_trusted() && iris_now_ms() < until) {
		iris_unit_wait(milliseconds);
	}
	if (!session->responded) {
		iris_unit_distrust("no answer to a session's stop");
	}
	return session->responded;
}

static void
on_signal(__unused void *context, __unused struct qcom_iris_session *session)
{
	/* (whoever waits looks again each time something came) */
}

static void
on_input_done(void *context, __unused struct qcom_iris_session *session, const struct qcom_iris_frame *frame)
{
	struct iris_client *c = context;

	if (frame->index < IRIS_INPUTS && c->input[frame->index].whose == THE_UNITS) {
		c->input[frame->index].whose = OURS;
	}
}

static void
on_output_done(void *context, __unused struct qcom_iris_session *session, const struct qcom_iris_frame *frame)
{
	struct iris_client *c = context;
	bool change = (frame->hfi_flags & HFI_BUF_FW_FLAG_PSC_LAST) != 0;

	if (frame->index < c->outputs && c->output[frame->index].whose == THE_UNITS) {
		if (frame->data_size != 0) {
			c->output[frame->index].whose = READY;
			c->output[frame->index].offset = frame->data_offset;
			c->output[frame->index].bytes = frame->data_size;
			event(c, frame->index, HAKIOS_IRIS_DECODED | (frame->error ? HAKIOS_IRIS_DAMAGED : 0) |
			    (c->session.encoder && frame->keyframe ? HAKIOS_IRIS_KEY : 0), frame->timestamp);
		} else {
			c->output[frame->index].whose = OURS;
			if (!frame->last && !c->stopping) {
				event(c, IRIS_NO_PICTURE, frame->error ? HAKIOS_IRIS_DAMAGED : 0, frame->timestamp);
			}
		}
	}
	if (change) {
		c->changed_last = true;
	} else if (frame->last && c->draining) {
		c->draining = false;
		event(c, IRIS_NO_PICTURE, HAKIOS_IRIS_LAST, 0);
	}
}

static void
on_change(void *context, __unused struct qcom_iris_session *session, const struct qcom_iris_stream_info *info)
{
	struct iris_client *c = context;

	c->said = *info;
	c->changed = true;
	c->changed_last = false;
}

static void
on_failed(void *context, __unused struct qcom_iris_session *session, uint32_t error)
{
	struct iris_client *c = context;

	if (!c->failed) {
		say("iris: session %u: failed (%#x) after %llu in, %llu out\n", c->id, error, c->taken, c->given);
	}
	c->failed = true;
}

static const struct qcom_iris_session_ops session_ops = {
	.send = on_send, .allocate = on_allocate, .release = on_release, .wait = on_wait, .signal = on_signal,
	.input_done = on_input_done, .output_done = on_output_done, .settings_change = on_change, .failed = on_failed,
};

/* ---- what follows from it ---------------------------------------------------------------------------------------- */

static void
outputs_free(struct iris_client *c)
{
	for (unsigned i = 0; i < c->outputs; i++) {
		iris_dma_free(c->output[i].dma);
		c->output[i].dma = NULL;
		c->output[i].whose = OURS;
	}
	c->outputs = 0;
}

/* the stream's size is known (or another one than before): its pictures' buffers, and the unit's output started */
static int
outputs_begin(struct iris_client *c)
{
	uint32_t count = MIN(MAX(c->said.output_min_count, 4) + IRIS_SPARE, IRIS_OUTPUTS);
	int result;

	c->now = c->said;
	c->changed = c->changed_last = false;
	if (c->now.output_size == 0 || c->now.crop_width == 0 || c->now.crop_height == 0 ||
	    c->now.crop_left + c->now.crop_width > c->now.output_width || c->now.crop_top + c->now.crop_height > c->now.output_height) {
		return EINVAL;
	}
	for (c->outputs = 0; c->outputs < count; c->outputs++) {
		c->output[c->outputs].dma = iris_dma_alloc(c->now.output_size);
		if (c->output[c->outputs].dma == NULL) {
			return ENOMEM;
		}
		c->output[c->outputs].whose = OURS;
	}
	result = qcom_iris_decoder_start_output(&c->session, c->now.output_width, c->now.output_height);
	if (result != 0) {
		return result < 0 ? -result : result;
	}
	c->outputs_on = true;
	say("iris: session %u: %ux%u of %ux%u, %u bits, %u pictures of %u KB\n", c->id, c->now.crop_width, c->now.crop_height,
	    c->now.output_width, c->now.output_height, (c->now.bit_depth & 0xffff) == 10 ? 10 : 8, c->outputs, c->now.output_size >> 10);
	return 0;
}

/* whether a picture of the size before is still with the caller, or on its way there */
static bool
pictures_out(const struct iris_client *c)
{
	for (unsigned i = 0; i < c->outputs; i++) {
		if (c->output[i].whose == READY || c->output[i].whose == THE_CALLERS) {
			return true;
		}
	}
	return false;
}

/* all that the unit's words of late ask for; with the session's `busy'. EIO when the session is over. */
static int
client_follow(struct iris_client *c)
{
	int result = 0;

	if (c->failed || !iris_unit_trusted()) {
		c->failed = true;
		return EIO;
	}
	if (c->changed && !c->outputs_on) {
		result = outputs_begin(c);
	} else if (c->changed && c->changed_last && !pictures_out(c)) {
		/* another size in the middle: all pictures of the old one are out (iris_vdec.c: the capture queue off and on again) */
		c->stopping = true;
		result = qcom_iris_session_stop(&c->session, false);
		c->stopping = false;
		if (result == 0) {
			c->outputs_on = false;
			outputs_free(c);
			result = outputs_begin(c);
		}
	}
	if (result != 0 || c->failed) {
		if (!c->failed) {
			say("iris: session %u: error %d at the stream's size (%ux%u)\n", c->id, result, c->said.output_width, c->said.output_height);
		}
		c->failed = true;
		return EIO;
	}
	if (c->draining && c->end_seen == 0 && (c->session.sub_state & QcomIrisSubDrainLast) != 0) {
		c->end_seen = iris_now_ms();
	}
	if (c->draining && c->end_seen != 0 && iris_now_ms() - c->end_seen >= 50) {
		/* (said on its own, without a buffer marked as the last: nothing came after it for a while) */
		c->draining = false;
		event(c, IRIS_NO_PICTURE, HAKIOS_IRIS_LAST, 0);
	}
	if (c->outputs_on && (c->session.sub_state & (QcomIrisSubOutputPause | QcomIrisSubDrainLast)) == 0) {
		for (unsigned i = 0; i < c->outputs; i++) {
			if (c->output[i].whose == OURS) {
				if (qcom_iris_session_queue_output(&c->session, i, c->output[i].dma->iova, c->output[i].dma->bytes) != 0) {
					c->failed = true;
					return EIO;
				}
				c->output[i].whose = THE_UNITS;
			}
		}
	}
	return 0;
}

/* ---- sessions ---------------------------------------------------------------------------------------------------- */

/* the session of that number, if it is this process's, for this call alone; NULL and *error otherwise */
static struct iris_client *
client_take(uint32_t id, int *error)
{
	uint64_t until = iris_now_ms() + 5 * IRIS_WAIT_MOST;

	for (;;) {
		struct iris_client *c = NULL;

		for (unsigned i = 0; i < IRIS_SESSIONS; i++) {
			if (clients[i] != NULL && clients[i]->id == id && clients[i]->pid == proc_selfpid()) {
				c = clients[i];
			}
		}
		if (c == NULL) {
			*error = EBADF;
			return NULL;
		}
		if (!c->busy) {
			c->busy = true;
			return c;
		}
		if (iris_now_ms() >= until) {
			*error = EBUSY;
			return NULL;
		}
		iris_unit_wait(10);
	}
}

/* closed, whatever state it is in, and everything it had given back; with its `busy', which nobody gets after this */
static void
client_close(struct iris_client *c, const char *why)
{
	if (c->known) {
		if (iris_unit_trusted() && c->outputs_on) {
			(void)qcom_iris_session_stop(&c->session, false);
		}
		if (iris_unit_trusted()) {
			(void)qcom_iris_session_stop(&c->session, true);
		}
		if (!iris_unit_trusted()) {
			c->session.state = QcomIrisDeinit;      /* (nobody there to be told: its buffers alone are given back) */
		}
		(void)qcom_iris_session_close(&c->session);
		qcom_iris_core_remove_session(&iris_core, &c->session);
	}
	outputs_free(c);
	for (unsigned i = 0; i < IRIS_INPUTS; i++) {
		iris_dma_free(c->input[i].dma);
	}
	say("iris: session %u: %s: %llu in, %llu out\n", c->id, why, c->taken, c->given);
	for (unsigned i = 0; i < IRIS_SESSIONS; i++) {
		if (clients[i] == c) {
			clients[i] = NULL;
		}
	}
	kfree_type(struct iris_client, c);
}

/* a step of an opening is done, with that result: 0, or an errno and the session closed again */
static int
client_opened(struct iris_client *c, int result)
{
	if (result != 0 || c->failed) {
		say("iris: session %u: not opened: error %d\n", c->id, result);
		client_close(c, "not opened");
		return result == 0 ? EIO : result < 0 ? -result : result;
	}
	return 0;
}

/* a new session of this process's, with its `busy', the unit running and the firmware told of it; 0 or an errno */
static int
client_begin(struct iris_client **made, bool encoder, uint32_t codec)
{
	struct iris_client *c;
	unsigned slot = 0;
	int result;

	while (slot < IRIS_SESSIONS && clients[slot] != NULL) {
		slot++;
	}
	if (slot == IRIS_SESSIONS) {
		return EMFILE;
	}
	c = kalloc_type(struct iris_client, Z_WAITOK | Z_ZERO);
	if (c == NULL) {
		return ENOMEM;
	}
	c->id = next_id++;
	c->pid = proc_selfpid();
	c->process = proc_uniqueid(current_proc());
	c->busy = true;
	clients[slot] = c;
	if ((result = iris_unit_start()) != 0) {
		client_close(c, "the unit does not start");
		return result;
	}
	c->ops = session_ops;
	c->ops.context = c;
	qcom_iris_session_init(&c->session, &c->ops, &iris_core.header_id, &iris_core.packet_id, qcom_iris_core_session_id(&iris_core), encoder,
	    codec == HAKIOS_IRIS_HEVC ? QcomIrisCodecHevc : QcomIrisCodecH264, iris_core.num_vpp_pipe);
	result = qcom_iris_core_add_session(&iris_core, &c->session);
	c->known = result == 0;
	if (result == 0) {
		result = qcom_iris_session_open(&c->session);
	}
	*made = c;
	return client_opened(c, result);
}

static int
client_open(struct hakios_iris_open *o)
{
	struct qcom_iris_buffer_query query = { 0 };
	struct iris_client *c;
	int result;

	if (o->codec > HAKIOS_IRIS_HEVC || o->width < 96 || o->height < 96 || o->width > 8192 || o->height > 8192 ||
	    (uint64_t)o->width * o->height > IRIS_MOST_PIXELS) {
		return EINVAL;
	}
	if ((result = client_begin(&c, false, o->codec)) != 0) {
		return result;
	}
	/* pictures in the order they were coded, each as soon as it is there: the toolbox's caller puts them in order */
	result = qcom_iris_session_set_cap(&c->session, QcomIrisCapOutputOrder, 1);
	if (result == 0) {
		result = qcom_iris_decoder_set_format(&c->session, o->width, o->height);
	}
	if (result == 0) {
		query.codec = c->session.codec;
		query.src_width = c->session.src_width;
		query.src_height = c->session.src_height;
		query.crop_width = o->width;
		query.crop_height = o->height;
		query.dst_width = c->session.dst_width;
		query.dst_height = c->session.dst_height;
		query.num_vpp_pipe = c->session.num_vpp_pipe;
		query.max_mbpf = 8192 * 4352 / 256;
		c->input_bytes = qcom_iris_buffer_size(&query, QcomIrisBufInput);
		for (unsigned i = 0; i < IRIS_INPUTS && result == 0; i++) {
			c->input[i].dma = iris_dma_alloc(c->input_bytes);
			result = c->input[i].dma == NULL ? -ENOMEM : 0;
		}
	}
	if (result == 0) {
		result = qcom_iris_decoder_start_input(&c->session);
	}
	if ((result = client_opened(c, result)) != 0) {
		return result;
	}
	say("iris: session %u: %s %ux%u for process %d\n", c->id, o->codec == HAKIOS_IRIS_HEVC ? "HEVC" : "H.264", o->width, o->height, c->pid);
	o->id = c->id;
	o->input_bytes = c->input_bytes;
	c->busy = false;
	return 0;
}

/* bits a second and pictures from key frame to key frame, 0: as they are. While it codes the unit takes them from the next picture on. */
static int
encoder_rates(struct iris_client *c, uint32_t bitrate, uint32_t gop)
{
	int result = 0;

	if (bitrate != 0) {
		result = qcom_iris_session_set_cap(&c->session, QcomIrisCapBitrate, bitrate);
		result = result != 0 ? result : qcom_iris_session_set_cap(&c->session, QcomIrisCapBitratePeak, bitrate / 2 * 3);
	}
	if (result == 0 && gop != 0) {
		result = qcom_iris_session_set_cap(&c->session, QcomIrisCapGopSize, gop - 1);   /* (the pictures between two) */
	}
	return result;
}

static int
encoder_open(struct hakios_iris_encode_open *o)
{
	bool hevc = o->codec == HAKIOS_IRIS_HEVC;
	struct qcom_iris_buffer_query query = { .encoder = true };
	struct iris_client *c;
	int result, profile;

	if (encodes == 0 || (hevc && encodes < 2)) {
		return ENODEV;
	}
	/* (V4L2's numbers: H.264 baseline 0, main 2, high 4; HEVC main 0) */
	profile = o->profile == 0 ? (hevc ? 0 : 4) : hevc ? (o->profile == 1 ? 0 : -1) :
	    o->profile == 66 ? 0 : o->profile == 77 ? 2 : o->profile == 100 ? 4 : -1;
	if (o->codec > HAKIOS_IRIS_HEVC || o->width < 128 || o->height < 128 || o->width > 8192 || o->height > 8192 ||
	    ((o->width | o->height) & 1) != 0 || (uint64_t)o->width * o->height > IRIS_MOST_PIXELS || o->fps == 0 || o->fps > 240 ||
	    o->bitrate < 1000 || o->bitrate > IRIS_BITRATE_MOST || o->gop == 0 || o->gop > 100000 || profile < 0) {
		return EINVAL;
	}
	if ((result = client_begin(&c, true, o->codec)) != 0) {
		return result;
	}
	c->width = o->width;
	c->height = o->height;
	c->stride = (o->width + 127) & ~127u;
	c->scanlines = (o->height + 31) & ~31u;
	result = qcom_iris_encoder_set_format(&c->session, o->width, o->height, c->stride, c->scanlines, o->fps);
	if (result == 0) {
		result = qcom_iris_session_set_cap(&c->session, hevc ? QcomIrisCapProfileHevc : QcomIrisCapProfileH264, profile);
	}
	if (result == 0 && !hevc && profile == 0) {
		result = qcom_iris_session_set_cap(&c->session, QcomIrisCapEntropyMode, 0);     /* (baseline has no CABAC) */
	}
	if (result == 0) {
		/* a decoder can begin at each key frame: a file is cut there, a stream joined */
		result = qcom_iris_session_set_cap(&c->session, QcomIrisCapPrependSpsPpsToIdr, 1);
	}
	if (result == 0) {
		result = encoder_rates(c, o->bitrate, o->gop);
	}
	if (result == 0) {
		query.codec = c->session.codec;
		query.src_width = c->session.src_width;
		query.src_height = c->session.src_height;
		query.crop_width = o->width;
		query.crop_height = o->height;
		query.dst_width = c->session.dst_width;
		query.dst_height = c->session.dst_height;
		query.num_vpp_pipe = c->session.num_vpp_pipe;
		query.max_mbpf = 8192 * 4352 / 256;
		query.frame_rc = 1;
		c->input_bytes = qcom_iris_buffer_size(&query, QcomIrisBufInput);
		c->output_bytes = qcom_iris_buffer_size(&query, QcomIrisBufOutput);
		if (c->input_bytes < c->stride * c->scanlines / 2 * 3 || c->output_bytes == 0) {
			result = EINVAL;
		}
		for (unsigned i = 0; i < IRIS_INPUTS && result == 0; i++) {
			c->input[i].dma = iris_dma_alloc(c->input_bytes);
			result = c->input[i].dma == NULL ? ENOMEM : 0;
		}
		while (c->outputs < IRIS_CODED && result == 0) {
			c->output[c->outputs].dma = iris_dma_alloc(c->output_bytes);
			result = c->output[c->outputs].dma == NULL ? ENOMEM : 0;
			c->outputs += result == 0;
		}
	}
	if (result == 0) {
		result = qcom_iris_encoder_start_input(&c->session);
	}
	if (result == 0) {
		result = qcom_iris_encoder_start_output(&c->session);
	}
	c->outputs_on = result == 0;
	if (result == 0) {
		result = client_follow(c);              /* (its buffers for the coded pictures) */
	}
	if ((result = client_opened(c, result)) != 0) {
		return result;
	}
	say("iris: session %u: %s encoder %ux%u, %u a second, %u kb/s, a key frame every %u, for process %d\n", c->id, hevc ? "HEVC" : "H.264",
	    o->width, o->height, o->fps, o->bitrate / 1000, o->gop, c->pid);
	o->id = c->id;
	o->output_bytes = c->output_bytes;
	o->reserved = 0;
	c->busy = false;
	return 0;
}

/* ---- the calls --------------------------------------------------------------------------------------------------- */

/* rows of a picture's plane into the unit's buffer, what lies past its edges like the edge (it is coded too, and then cut off) */
static int
plane_in(vm_offset_t to, uint32_t stride, uint32_t scanlines, user_addr_t from, uint32_t from_stride, uint32_t bytes, uint32_t rows,
    uint32_t sample)
{
	int result = 0;

	for (uint32_t row = 0; row < rows && result == 0; row++) {
		uint8_t *line = (uint8_t *)(to + (vm_offset_t)stride * row);

		result = copyin(from + (user_addr_t)from_stride * row, line, bytes);
		for (uint32_t x = bytes; x < stride && result == 0; x++) {
			line[x] = line[x - sample];
		}
	}
	for (uint32_t row = rows; row < scanlines && result == 0; row++) {
		memcpy((void *)(to + (vm_offset_t)stride * row), (const void *)(to + (vm_offset_t)stride * (rows - 1)), stride);
	}
	return result;
}

static int
encode(struct iris_client *c, const struct hakios_iris_encode *e)
{
	uint64_t until = iris_now_ms() + MIN(e->timeout_ms, IRIS_WAIT_MOST);
	int result;

	if (e->luma == 0 || e->chroma == 0 || e->luma_stride < c->width || e->chroma_stride < c->width || (e->flags & ~HAKIOS_IRIS_KEY) != 0) {
		return EINVAL;
	}
	for (;;) {
		iris_unit_wait(0);
		if ((result = client_follow(c)) != 0) {
			return result;
		}
		for (unsigned i = 0; i < IRIS_INPUTS && (c->session.sub_state & QcomIrisSubDrain) == 0; i++) {
			struct iris_dma *dma = c->input[i].dma;
			vm_size_t luma = (vm_size_t)c->stride * c->scanlines;

			if (c->input[i].whose != OURS) {
				continue;
			}
			lck_mtx_unlock(&iris_lock);
			result = plane_in(dma->va, c->stride, c->scanlines, (user_addr_t)e->luma, e->luma_stride, c->width, c->height, 1);
			if (result == 0) {
				result = plane_in(dma->va + luma, c->stride, c->scanlines / 2, (user_addr_t)e->chroma, e->chroma_stride, c->width,
				    c->height / 2, 2);
			}
			if (result == 0) {
				hakios_cache_clean(dma->va, dma->va + luma / 2 * 3);
			}
			lck_mtx_lock(&iris_lock);
			if (result != 0) {
				return result;
			}
			if ((result = client_follow(c)) != 0) {
				return result;
			}
			if (((e->flags & HAKIOS_IRIS_KEY) != 0 && qcom_iris_encoder_request_sync_frame(&c->session) != 0) ||
			    qcom_iris_session_queue_input(&c->session, i, dma->iova, dma->bytes, 0, (uint32_t)(luma / 2 * 3), e->tag, 0) != 0) {
				c->failed = true;
				return EIO;
			}
			c->input[i].whose = THE_UNITS;
			c->taken++;
			return 0;
		}
		if (iris_now_ms() >= until) {
			return EAGAIN;
		}
		iris_unit_wait(IRIS_WAIT_MOST);
	}
}

static int
submit(struct iris_client *c, const struct hakios_iris_submit *s)
{
	uint64_t until = iris_now_ms() + MIN(s->timeout_ms, IRIS_WAIT_MOST);
	int result;

	if (s->bytes == 0 || s->bytes > c->input_bytes) {
		return EMSGSIZE;
	}
	for (;;) {
		iris_unit_wait(0);
		if ((result = client_follow(c)) != 0) {
			return result;
		}
		for (unsigned i = 0; i < IRIS_INPUTS && !c->draining; i++) {
			struct iris_dma *dma = c->input[i].dma;

			if (c->input[i].whose != OURS) {
				continue;
			}
			lck_mtx_unlock(&iris_lock);
			result = copyin((user_addr_t)s->data, (void *)dma->va, s->bytes);
			if (result == 0) {
				hakios_cache_clean(dma->va, dma->va + s->bytes);
			}
			lck_mtx_lock(&iris_lock);
			if (result != 0) {
				return result;
			}
			if ((result = client_follow(c)) != 0) {
				return result;
			}
			if (qcom_iris_session_queue_input(&c->session, i, dma->iova, dma->bytes, 0, s->bytes, s->tag, 0) != 0) {
				c->failed = true;
				return EIO;
			}
			c->input[i].whose = THE_UNITS;
			c->taken++;
			return 0;
		}
		if (iris_now_ms() >= until) {
			return EAGAIN;
		}
		iris_unit_wait(IRIS_WAIT_MOST);
	}
}

/* until there is an event (0), nothing more comes (EIO), or the time is over (EAGAIN) */
static int
event_wait(struct iris_client *c, uint32_t ms)
{
	uint64_t until = iris_now_ms() + MIN(ms, IRIS_WAIT_MOST);
	int result;

	for (;;) {
		iris_unit_wait(0);
		result = client_follow(c);
		if (c->events != 0) {                   /* (what came before a failure is still good) */
			return 0;
		}
		if (result != 0) {
			return result;
		}
		if (iris_now_ms() >= until) {
			return EAGAIN;
		}
		iris_unit_wait(IRIS_WAIT_MOST);
	}
}

/* the first event is taken: the end of a drain lets the unit go on */
static void
event_taken(struct iris_client *c)
{
	uint32_t flags = c->event[c->first].flags;

	c->first = (c->first + 1) % IRIS_EVENTS;
	c->events--;
	if ((flags & HAKIOS_IRIS_LAST) && !c->failed) {
		c->end_seen = 0;
		if ((c->session.sub_state & QcomIrisSubDrainLast) != 0 &&
		    (c->session.encoder ? qcom_iris_encoder_resume(&c->session) : qcom_iris_decoder_resume(&c->session)) != 0) {
			c->failed = true;               /* (the pictures are all there; the next call says so) */
		}
	}
}

static int
receive(struct iris_client *c, struct hakios_iris_receive *r)
{
	int result = event_wait(c, r->timeout_ms);

	if (result != 0) {
		return result;
	}
	r->index = c->event[c->first].index;
	r->flags = c->event[c->first].flags;
	r->tag = c->event[c->first].tag;
	r->width = c->now.crop_width;
	r->height = c->now.crop_height;
	r->depth = (c->now.bit_depth & 0xffff) == 10 ? 10 : 8;
	r->reserved = 0;
	if (r->flags & HAKIOS_IRIS_DECODED) {
		c->output[r->index].whose = THE_CALLERS;
	}
	event_taken(c);
	return 0;
}

static int
coded(struct iris_client *c, struct hakios_iris_coded *r)
{
	int result = event_wait(c, r->timeout_ms);
	uint32_t index;

	if (result != 0) {
		return result;
	}
	index = c->event[c->first].index;
	r->flags = c->event[c->first].flags & ~HAKIOS_IRIS_DECODED;
	r->tag = c->event[c->first].tag;
	r->bytes = r->reserved = 0;
	if (index != IRIS_NO_PICTURE) {
		struct iris_buffer *b = &c->output[index];

		if (b->offset > b->dma->bytes || b->bytes > b->dma->bytes - b->offset) {
			say("iris: session %u: %u bytes at %u of a buffer of %u\n", c->id, b->bytes, b->offset, b->dma->bytes);
			c->failed = true;
			return EIO;
		}
		if (b->bytes > r->capacity) {
			return EMSGSIZE;                /* (it is still there: asked again with room for output_bytes) */
		}
		event_taken(c);
		b->whose = THE_CALLERS;
		lck_mtx_unlock(&iris_lock);
		hakios_cache_invalidate(b->dma->va + b->offset, b->dma->va + b->offset + b->bytes);
		result = copyout((const void *)(b->dma->va + b->offset), (user_addr_t)r->data, b->bytes);
		lck_mtx_lock(&iris_lock);
		b->whose = OURS;
		r->bytes = b->bytes;
		c->given += result == 0;
		(void)client_follow(c);
		return result;
	}
	event_taken(c);
	return 0;
}

static int
plane_out(vm_offset_t from, uint32_t stride, user_addr_t to, uint32_t to_stride, uint32_t bytes, uint32_t rows)
{
	int result = 0;

	/* (the unit wrote it past the caches: what they may have read ahead meanwhile is dropped) */
	hakios_cache_invalidate(from, from + (vm_offset_t)stride * (rows - 1) + bytes);
	for (uint32_t row = 0; row < rows && result == 0; row++) {
		result = copyout((const void *)(from + (vm_offset_t)stride * row), to + (user_addr_t)to_stride * row, bytes);
	}
	return result;
}

static int
picture(struct iris_client *c, const struct hakios_iris_picture *p)
{
	const struct qcom_iris_stream_info *i = &c->now;
	uint32_t sample = (i->bit_depth & 0xffff) == 10 ? 2 : 1;
	uint32_t stride = sample == 2 ? (i->output_width * 2 + 255) & ~255u : i->output_width;
	uint32_t rows = (i->crop_height + 1) / 2, bytes = ((i->crop_width + 1) & ~1u) * sample;
	uint64_t chroma_at = (uint64_t)stride * i->output_height;
	int result = 0;

	if (p->index >= c->outputs || c->output[p->index].whose != THE_CALLERS) {
		return EINVAL;
	}
	if (p->luma != 0) {
		const struct iris_dma *dma = c->output[p->index].dma;
		uint32_t left = i->crop_left & ~1u, top = i->crop_top & ~1u;

		if (p->width != i->crop_width || p->height != i->crop_height || p->luma_stride < i->crop_width * sample ||
		    p->chroma_stride < bytes || p->chroma == 0 ||
		    chroma_at + (uint64_t)stride * (top / 2 + rows) > dma->bytes || left * sample + bytes > stride) {
			return EINVAL;                  /* (it stays the caller's: asked again rightly, or let go) */
		}
		lck_mtx_unlock(&iris_lock);
		result = plane_out(dma->va + (vm_offset_t)stride * top + left * sample, stride, (user_addr_t)p->luma, p->luma_stride,
		    i->crop_width * sample, i->crop_height);
		if (result == 0) {
			result = plane_out(dma->va + chroma_at + (vm_offset_t)stride * (top / 2) + left * sample, stride, (user_addr_t)p->chroma,
			    p->chroma_stride, bytes, rows);
		}
		lck_mtx_lock(&iris_lock);
		if (result == 0) {
			c->given++;
			pictures++;
		}
	}
	c->output[p->index].whose = OURS;
	(void)client_follow(c);
	return result;
}

static int
drain(struct iris_client *c)
{
	uint64_t until = iris_now_ms() + IRIS_WAIT_MOST;
	int result;

	if (c->draining) {
		return EALREADY;
	}
	for (;;) {
		iris_unit_wait(0);
		if ((result = client_follow(c)) != 0) {
			return result;
		}
		if (c->taken == 0) {
			event(c, IRIS_NO_PICTURE, HAKIOS_IRIS_LAST, 0);
			return 0;
		}
		if (c->outputs_on) {
			break;
		}
		if (iris_now_ms() >= until) {
			return EIO;                     /* (the unit has not found the stream's beginning in what it was given) */
		}
		iris_unit_wait(IRIS_WAIT_MOST);
	}
	c->end_seen = 0;
	c->draining = true;
	if ((c->session.encoder ? qcom_iris_encoder_drain(&c->session) : qcom_iris_decoder_drain(&c->session)) != 0) {
		c->failed = true;
		return EIO;
	}
	return 0;
}

static int
iris_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flag, __unused struct proc *p)
{
	struct iris_client *c;
	int result = 0;

	lck_mtx_lock(&iris_lock);
	if (command == HAKIOS_IRIS_INFO) {
		struct hakios_iris_info *info = (struct hakios_iris_info *)data;

		bzero(info, sizeof(*info));
		info->abi = HAKIOS_IRIS_ABI;
		info->sessions_most = IRIS_SESSIONS;
		for (unsigned i = 0; i < IRIS_SESSIONS; i++) {
			info->sessions += clients[i] != NULL;
		}
		info->input_most = 4096 * 2304 * 3 / 4;
		info->pictures = pictures;
		info->recoveries = iris_recoveries;
		info->interrupts = (uint32_t)iris_interrupts;
		strlcpy(info->version, iris_core.version, sizeof(info->version));
	} else if (command == HAKIOS_IRIS_OPEN) {
		result = client_open((struct hakios_iris_open *)data);
	} else if (command == HAKIOS_IRIS_ENCODES) {
		*(uint32_t *)(void *)data = encodes;
	} else if (command == HAKIOS_IRIS_ENCODE_OPEN) {
		result = encoder_open((struct hakios_iris_encode_open *)data);
	} else if (command == HAKIOS_IRIS_SUBMIT || command == HAKIOS_IRIS_RECEIVE || command == HAKIOS_IRIS_PICTURE ||
	    command == HAKIOS_IRIS_ENCODE || command == HAKIOS_IRIS_CODED || command == HAKIOS_IRIS_ENCODE_SET ||
	    command == HAKIOS_IRIS_DRAIN || command == HAKIOS_IRIS_CLOSE) {
		bool of_encoder = command == HAKIOS_IRIS_ENCODE || command == HAKIOS_IRIS_CODED || command == HAKIOS_IRIS_ENCODE_SET;

		/* (every one of these begins with the session's number) */
		c = client_take(*(const uint32_t *)(const void *)data, &result);
		if (c != NULL && command == HAKIOS_IRIS_CLOSE) {
			client_close(c, "closed");
		} else if (c != NULL && command != HAKIOS_IRIS_DRAIN && of_encoder != c->session.encoder) {
			result = EINVAL;                /* (a decoder is not given pictures, nor an encoder coded ones) */
			c->busy = false;
		} else if (c != NULL && of_encoder) {
			if (command == HAKIOS_IRIS_ENCODE_SET) {
				const struct hakios_iris_encode_set *set = (const struct hakios_iris_encode_set *)data;

				result = c->failed ? EIO : set->bitrate > IRIS_BITRATE_MOST || (set->bitrate != 0 && set->bitrate < 1000) ||
				    set->gop > 100000 ? EINVAL : encoder_rates(c, set->bitrate, set->gop) != 0 ? EIO : 0;
			} else {
				result = command == HAKIOS_IRIS_ENCODE ? encode(c, (const struct hakios_iris_encode *)data) :
				    coded(c, (struct hakios_iris_coded *)data);
			}
			c->busy = false;
		} else if (c != NULL) {
			result = command == HAKIOS_IRIS_SUBMIT ? submit(c, (const struct hakios_iris_submit *)data) :
			    command == HAKIOS_IRIS_RECEIVE ? receive(c, (struct hakios_iris_receive *)data) :
			    command == HAKIOS_IRIS_PICTURE ? picture(c, (const struct hakios_iris_picture *)data) : drain(c);
			c->busy = false;
		}
	} else {
		result = ENOTTY;
	}
	lck_mtx_unlock(&iris_lock);
	return result;
}

static int
iris_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

/* (a character device's close comes once, at the last close: iris_device_work() finds the sessions of processes that are gone) */
static int
iris_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&iris_lock);
	for (unsigned i = 0; i < IRIS_SESSIONS; i++) {
		if (clients[i] != NULL && !clients[i]->busy) {
			clients[i]->busy = true;
			client_close(clients[i], "the device closed");
		}
	}
	lck_mtx_unlock(&iris_lock);
	return 0;
}

unsigned
iris_device_work(void)
{
	static uint64_t looked;
	uint64_t now = iris_now_ms();
	unsigned count = 0;
	bool look = now - looked >= 2000;

	looked = look ? now : looked;
	for (unsigned i = 0; i < IRIS_SESSIONS; i++) {
		struct iris_client *c = clients[i];

		if (c != NULL && !c->busy && look) {
			proc_t p = proc_find(c->pid);
			bool there = p != NULL && proc_uniqueid(p) == c->process;

			if (p != NULL) {
				proc_rele(p);
			}
			if (!there) {
				c->busy = true;
				client_close(c, "its process is gone");
			}
		}
		count += clients[i] != NULL;
	}
	return count;
}

static const struct cdevsw iris_cdevsw = {
	.d_open = iris_open, .d_close = iris_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = iris_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

bool
iris_device_make(void)
{
	(void)PE_parse_boot_argn("iris_enc", &encodes, sizeof(encodes));
	encodes = MIN(encodes, 2);
	major_number = cdevsw_add(-1, &iris_cdevsw);
	if (major_number < 0 ||
	    devfs_make_node(makedev(major_number, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-iris") == NULL) {
		say("iris: /dev/hakios-iris cannot be made\n");
		return false;
	}
	say("iris: /dev/hakios-iris is there: H.264 and HEVC in hardware%s\n", encodes == 0 ? "" : encodes == 1 ? ", and H.264 encoded" :
	    ", and both encoded");
	return true;
}
