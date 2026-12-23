/*
 * iris_decoder.c (2026-12-23): a session of the kernel's hardware video decoder; iris_decoder.h says what for.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "iris_decoder.h"
#include "../../../userland/userland/src/board/iris.h"

#define TAGS    64      /* more than the unit ever holds: its 4 inputs, 32 pictures */

struct iris_decoder {
	int fd;
	uint32_t id, input_bytes;
	bool hevc, sets_next;                   /* the parameter sets go in front of the next sample, key frame or not */
	unsigned length_size;
	uint8_t *sets;                          /* the record's, with start codes */
	size_t sets_size;
	uint8_t *ready;                         /* the sample made ready */
	size_t ready_size, ready_room;
	uint64_t serial;                        /* the unit is given numbers of ours: a caller's need not be different ones */
	int64_t frames[TAGS];
	char why[96];
};

static const uint8_t start_code[4] = { 0, 0, 0, 1 };

unsigned
iris_record_length_size(bool hevc, const uint8_t *record, size_t record_size)
{
	return hevc ? (record_size > 21 ? (record[21] & 3) + 1u : 0) : record_size > 4 ? (record[4] & 3) + 1u : 0;
}

/* one parameter set of a record, behind its 16-bit length, with a start code to `out' (NULL: only counted) */
static bool
one_set(const uint8_t *record, size_t size, size_t *at, uint8_t *out, size_t *length)
{
	size_t bytes;

	if (size - *at < 2 || size - *at - 2 < (bytes = (size_t)record[*at] << 8 | record[*at + 1])) {
		return false;
	}
	if (out != NULL) {
		memcpy(out + *length, start_code, 4);
		memcpy(out + *length + 4, record + *at + 2, bytes);
	}
	*length += 4 + bytes;
	*at += 2 + bytes;
	return true;
}

/* the parameter sets of an avcC (ISO 14496-15, 5.3.3) or hvcC (8.3.3) record in Annex B form; the bytes, 0: not a record */
static size_t
parameter_sets(bool hevc, const uint8_t *record, size_t size, uint8_t *out)
{
	size_t length = 0, at;

	if (hevc) {
		if (size < 23) {
			return 0;
		}
		at = 23;
		for (unsigned arrays = record[22]; arrays > 0; arrays--) {
			unsigned count;

			if (size - at < 3) {
				return 0;
			}
			count = (unsigned)record[at + 1] << 8 | record[at + 2];
			at += 3;
			for (; count > 0; count--) {
				if (!one_set(record, size, &at, out, &length)) {
					return 0;
				}
			}
		}
		return length;
	}
	if (size < 7) {
		return 0;
	}
	at = 5;
	for (unsigned kind = 0; kind < 2; kind++) {     /* sequence parameter sets (5 bits of a count), picture parameter sets (8) */
		if (at >= size) {
			return 0;
		}
		for (unsigned count = kind == 0 ? record[at++] & 31 : record[at++]; count > 0; count--) {
			if (!one_set(record, size, &at, out, &length)) {
				return 0;
			}
		}
	}
	return length;
}

/* the next NAL unit of a sample; false at the end, or (*damaged) where a length leads out of it */
static bool
next_unit(unsigned length_size, const uint8_t *sample, size_t size, size_t *at, const uint8_t **unit, size_t *bytes, bool *damaged)
{
	while (*at < size) {
		size_t n = 0;

		if (size - *at < length_size) {
			*damaged = true;
			return false;
		}
		for (unsigned i = 0; i < length_size; i++) {
			n = n << 8 | sample[(*at)++];
		}
		if (n > size - *at) {
			*damaged = true;
			return false;
		}
		*unit = sample + *at;
		*bytes = n;
		*at += n;
		if (n != 0) {
			return true;
		}
	}
	return false;
}

bool
iris_sample_is_key(bool hevc, unsigned length_size, const uint8_t *sample, size_t size)
{
	const uint8_t *unit;
	size_t at = 0, bytes;
	bool damaged = false;

	while (length_size != 0 && next_unit(length_size, sample, size, &at, &unit, &bytes, &damaged)) {
		unsigned type = hevc ? unit[0] >> 1 & 63 : unit[0] & 31;

		if (hevc ? type >= 16 && type <= 21 : type == 5) {
			return true;
		}
	}
	return false;
}

static int
gone(struct iris_decoder *d, const char *what)
{
	snprintf(d->why, sizeof(d->why), "%s: %s", what, strerror(errno));
	return IRIS_GONE;
}

struct iris_decoder *
iris_decoder_open(bool hevc, uint32_t width, uint32_t height, const uint8_t *record, size_t record_size, char why[96])
{
	struct iris_decoder *d = calloc(1, sizeof(*d));
	struct hakios_iris_info info;
	struct hakios_iris_open o = { .codec = hevc ? HAKIOS_IRIS_HEVC : HAKIOS_IRIS_H264, .width = width, .height = height };

	why[0] = 0;
	if (d == NULL) {
		snprintf(why, 96, "no memory");
		return NULL;
	}
	d->fd = open(HAKIOS_IRIS_DEVICE, O_RDWR | O_CLOEXEC);
	if (d->fd < 0) {
		snprintf(why, 96, "%s: %s", HAKIOS_IRIS_DEVICE, strerror(errno));       /* (ENOENT: no iris=2, or it did not work) */
		free(d);
		return NULL;
	}
	d->hevc = hevc;
	d->sets_next = true;
	d->length_size = iris_record_length_size(hevc, record, record_size);
	d->sets_size = parameter_sets(hevc, record, record_size, NULL);
	d->sets = d->sets_size != 0 ? malloc(d->sets_size) : NULL;
	if (d->sets == NULL || d->length_size == 0 || d->length_size == 3) {
		snprintf(why, 96, "no parameter sets in the stream's record");
	} else if (ioctl(d->fd, HAKIOS_IRIS_INFO, &info) != 0 || info.abi != HAKIOS_IRIS_ABI) {
		snprintf(why, 96, "the kernel's decoder is of another version");
	} else if (ioctl(d->fd, HAKIOS_IRIS_OPEN, &o) != 0) {
		snprintf(why, 96, "the hardware does not take it: %s", strerror(errno));
	} else {
		(void)parameter_sets(hevc, record, record_size, d->sets);
		d->id = o.id;
		d->input_bytes = o.input_bytes;
		return d;
	}
	iris_decoder_close(d);
	return NULL;
}

void
iris_decoder_close(struct iris_decoder *d)
{
	struct hakios_iris_session s = { 0 };

	if (d == NULL) {
		return;
	}
	if (d->id != 0) {
		s.id = d->id;
		(void)ioctl(d->fd, HAKIOS_IRIS_CLOSE, &s);
	}
	close(d->fd);
	free(d->sets);
	free(d->ready);
	free(d);
}

const char *
iris_decoder_why(const struct iris_decoder *d)
{
	return d->why;
}

int
iris_decoder_prepare(struct iris_decoder *d, const uint8_t *sample, size_t size)
{
	bool key = iris_sample_is_key(d->hevc, d->length_size, sample, size), damaged = false;
	size_t at = 0, bytes, room = d->sets_size + size + 4 * (size / (d->length_size + 1) + 1);      /* (a unit is a byte at least) */
	const uint8_t *unit;

	if (d->length_size == 4) {
		room = d->sets_size + size;
	}
	d->ready_size = 0;
	if (room > d->ready_room) {
		uint8_t *grown = realloc(d->ready, room);

		if (grown == NULL) {
			snprintf(d->why, sizeof(d->why), "no memory for a sample of %zu bytes", size);
			return IRIS_GONE;
		}
		d->ready = grown;
		d->ready_room = room;
	}
	if (key || d->sets_next) {
		memcpy(d->ready, d->sets, d->sets_size);
		d->ready_size = d->sets_size;
	}
	while (next_unit(d->length_size, sample, size, &at, &unit, &bytes, &damaged)) {
		memcpy(d->ready + d->ready_size, start_code, 4);
		memcpy(d->ready + d->ready_size + 4, unit, bytes);
		d->ready_size += 4 + bytes;
	}
	if (damaged || d->ready_size == 0 || d->ready_size > d->input_bytes) {
		snprintf(d->why, sizeof(d->why), "a sample of %zu bytes: %s", size, damaged || d->ready_size == 0 ? "not one" : "too large");
		return IRIS_GONE;
	}
	return IRIS_DONE;
}

int
iris_decoder_submit(struct iris_decoder *d, int64_t frame, unsigned ms)
{
	struct hakios_iris_submit s = { .id = d->id, .timeout_ms = ms, .data = (uintptr_t)d->ready, .bytes = (uint32_t)d->ready_size,
		.tag = d->serial + 1 };

	if (ioctl(d->fd, HAKIOS_IRIS_SUBMIT, &s) != 0) {
		return errno == EAGAIN || errno == EINTR ? IRIS_LATER : gone(d, "a sample given");
	}
	d->serial++;
	d->frames[d->serial % TAGS] = frame;
	d->sets_next = false;
	return IRIS_DONE;
}

int
iris_decoder_receive(struct iris_decoder *d, struct iris_event *e, unsigned ms)
{
	struct hakios_iris_receive r = { .id = d->id, .timeout_ms = ms };

	if (ioctl(d->fd, HAKIOS_IRIS_RECEIVE, &r) != 0) {
		return errno == EAGAIN || errno == EINTR ? IRIS_LATER : gone(d, "a picture waited for");
	}
	*e = (struct iris_event){ .index = r.index, .flags = r.flags, .width = r.width, .height = r.height, .depth = r.depth };
	if (!(r.flags & HAKIOS_IRIS_LAST)) {
		if (r.tag == 0 || r.tag > d->serial || d->serial - r.tag >= TAGS) {
			if (r.flags & HAKIOS_IRIS_DECODED) {
				(void)iris_decoder_picture(d, e, NULL, 0, NULL, 0);
			}
			snprintf(d->why, sizeof(d->why), "a picture for sample %llu of %llu", (unsigned long long)r.tag, (unsigned long long)d->serial);
			return IRIS_GONE;
		}
		e->frame = d->frames[r.tag % TAGS];
	}
	return IRIS_DONE;
}

int
iris_decoder_picture(struct iris_decoder *d, const struct iris_event *e, void *luma, size_t luma_stride, void *chroma, size_t chroma_stride)
{
	struct hakios_iris_picture p = { .id = d->id, .index = e->index, .luma = (uintptr_t)luma, .chroma = (uintptr_t)chroma,
		.luma_stride = (uint32_t)luma_stride, .chroma_stride = (uint32_t)chroma_stride, .width = e->width, .height = e->height };

	if (ioctl(d->fd, HAKIOS_IRIS_PICTURE, &p) == 0) {
		return IRIS_DONE;
	}
	(void)gone(d, "a picture copied");
	if (luma != NULL) {
		/* (refused, it is still ours to give back) */
		p.luma = p.chroma = 0;
		(void)ioctl(d->fd, HAKIOS_IRIS_PICTURE, &p);
	}
	return IRIS_GONE;
}

int
iris_decoder_drain(struct iris_decoder *d)
{
	struct hakios_iris_session s = { .id = d->id };

	d->sets_next = true;
	return ioctl(d->fd, HAKIOS_IRIS_DRAIN, &s) == 0 ? IRIS_DONE : gone(d, "the end asked for");
}

/* ---- the samples since the last key frame */

static void
history_drop(struct iris_history *h, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		h->bytes -= h->sample[i].size;
		free(h->sample[i].data);
	}
	h->count -= count;
	if (count != 0) {
		memmove(h->sample, h->sample + count, h->count * sizeof(*h->sample));
	}
}

void
iris_history_add(struct iris_history *h, uint8_t *data, uint32_t size, int64_t frame, bool key)
{
	if (h->sample == NULL) {
		h->sample = calloc(IRIS_KEPT_MOST, sizeof(*h->sample));
	}
	if (h->sample != NULL && (h->count == IRIS_KEPT_MOST || h->bytes + size > IRIS_KEPT_BYTES)) {
		history_drop(h, h->count);
		h->whole = false;
	}
	h->whole = h->whole || key;
	if (h->sample == NULL || !h->whole || size > IRIS_KEPT_BYTES) {
		free(data);
		h->whole = false;
		return;
	}
	h->sample[h->count++] = (struct iris_kept){ data, size, frame, key };
	h->bytes += size;
}

void
iris_history_trim(struct iris_history *h, bool (*waited)(void *context, int64_t frame), void *context)
{
	unsigned last = h->count;

	while (last > 0 && !h->sample[last - 1].key) {
		last--;
	}
	if (last <= 1) {
		return;
	}
	for (unsigned i = 0; i < last - 1; i++) {
		if (waited(context, h->sample[i].frame)) {
			return;
		}
	}
	history_drop(h, last - 1);
}

void
iris_history_clear(struct iris_history *h)
{
	if (h->sample != NULL) {
		history_drop(h, h->count);
	}
	free(h->sample);
	*h = (struct iris_history){ 0 };
}
