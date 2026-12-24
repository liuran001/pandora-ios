/*
 * iris_encoder.c (2026-12-24): a session of the kernel's hardware video encoder; iris_encoder.h says what for.
 * The hvcC record follows UniXNU/QcomIris's kernel/VtHost.cpp (configurationRecord; b42b99fd, BSD-2-Clause-Patent).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "iris_encoder.h"
#include "../../../userland/userland/src/board/iris.h"

#define GIVEN   32      /* more than the unit ever holds: its 4 inputs, 6 coded pictures */

struct iris_encoder {
	int fd;
	uint32_t id, capacity;
	uint8_t *data;                          /* the last coded picture */
	uint64_t last_tag;
	struct { uint64_t tag; int64_t frame; } given[GIVEN];
	uint64_t serial;
	char why[96];
};

static int
encoder_gone(struct iris_encoder *e, const char *what)
{
	snprintf(e->why, sizeof(e->why), "%s: %s", what, strerror(errno));
	return IRIS_GONE;
}

unsigned
iris_encoder_level(void)
{
	uint32_t level = 0;
	int fd = open(HAKIOS_IRIS_DEVICE, O_RDWR | O_CLOEXEC);

	if (fd >= 0) {
		if (ioctl(fd, HAKIOS_IRIS_ENCODES, &level) != 0) {
			level = 0;              /* (a kernel from before it) */
		}
		close(fd);
	}
	return level;
}

struct iris_encoder *
iris_encoder_open(const struct iris_encoder_want *want, char why[96])
{
	struct iris_encoder *e = calloc(1, sizeof(*e));
	struct hakios_iris_encode_open o = { .codec = want->hevc ? HAKIOS_IRIS_HEVC : HAKIOS_IRIS_H264, .width = want->width,
		.height = want->height, .fps = want->fps, .bitrate = want->bitrate, .gop = want->gop, .profile = want->profile };

	why[0] = 0;
	if (e == NULL) {
		snprintf(why, 96, "no memory");
		return NULL;
	}
	e->fd = open(HAKIOS_IRIS_DEVICE, O_RDWR | O_CLOEXEC);
	if (e->fd < 0) {
		snprintf(why, 96, "%s: %s", HAKIOS_IRIS_DEVICE, strerror(errno));
		free(e);
		return NULL;
	}
	if (ioctl(e->fd, HAKIOS_IRIS_ENCODE_OPEN, &o) != 0) {
		snprintf(why, 96, "the hardware does not take it: %s", strerror(errno));
	} else {
		e->id = o.id;
		e->capacity = o.output_bytes;
		e->data = malloc(e->capacity);
		if (e->data != NULL) {
			return e;
		}
		snprintf(why, 96, "no memory for %u bytes", o.output_bytes);
	}
	iris_encoder_close(e);
	return NULL;
}

void
iris_encoder_close(struct iris_encoder *e)
{
	struct hakios_iris_session s = { 0 };

	if (e == NULL) {
		return;
	}
	if (e->id != 0) {
		s.id = e->id;
		(void)ioctl(e->fd, HAKIOS_IRIS_CLOSE, &s);
	}
	close(e->fd);
	free(e->data);
	free(e);
}

const char *
iris_encoder_why(const struct iris_encoder *e)
{
	return e->why;
}

int
iris_encoder_submit(struct iris_encoder *e, const void *luma, size_t luma_stride, const void *chroma, size_t chroma_stride,
    int64_t time_us, bool key, int64_t frame, unsigned ms)
{
	uint64_t tag = time_us > 0 && (uint64_t)time_us > e->last_tag ? (uint64_t)time_us : e->last_tag + 1;
	struct hakios_iris_encode s = { .id = e->id, .timeout_ms = ms, .luma = (uintptr_t)luma, .chroma = (uintptr_t)chroma,
		.luma_stride = (uint32_t)luma_stride, .chroma_stride = (uint32_t)chroma_stride, .flags = key ? HAKIOS_IRIS_KEY : 0, .tag = tag };

	if (ioctl(e->fd, HAKIOS_IRIS_ENCODE, &s) != 0) {
		return errno == EAGAIN ? IRIS_LATER : encoder_gone(e, "a picture");
	}
	e->last_tag = tag;
	e->given[e->serial % GIVEN].tag = tag;
	e->given[e->serial % GIVEN].frame = frame;
	e->serial++;
	return IRIS_DONE;
}

int
iris_encoder_coded(struct iris_encoder *e, struct iris_coded *c, unsigned ms)
{
	struct hakios_iris_coded r = { .id = e->id, .timeout_ms = ms, .data = (uintptr_t)e->data, .capacity = e->capacity };

	memset(c, 0, sizeof(*c));
	if (ioctl(e->fd, HAKIOS_IRIS_CODED, &r) != 0) {
		return errno == EAGAIN ? IRIS_LATER : encoder_gone(e, "a coded picture");
	}
	if (r.flags & HAKIOS_IRIS_LAST) {
		c->last = true;
		return IRIS_DONE;
	}
	for (unsigned i = 0; i < GIVEN; i++) {
		if (e->given[i].tag == r.tag && r.tag != 0) {
			c->frame = e->given[i].frame;
			c->key = (r.flags & HAKIOS_IRIS_KEY) != 0;
			c->bytes = (r.flags & HAKIOS_IRIS_DAMAGED) != 0 ? 0 : r.bytes;
			c->data = c->bytes != 0 ? e->data : NULL;
			return IRIS_DONE;
		}
	}
	errno = ERANGE;
	return encoder_gone(e, "a coded picture of no time that was given");
}

int
iris_encoder_drain(struct iris_encoder *e)
{
	struct hakios_iris_session s = { .id = e->id };

	return ioctl(e->fd, HAKIOS_IRIS_DRAIN, &s) == 0 ? IRIS_DONE : encoder_gone(e, "the end asked for");
}

int
iris_encoder_set(struct iris_encoder *e, uint32_t bitrate, uint32_t gop)
{
	struct hakios_iris_encode_set s = { .id = e->id, .bitrate = bitrate, .gop = gop };

	return ioctl(e->fd, HAKIOS_IRIS_ENCODE_SET, &s) == 0 ? IRIS_DONE : encoder_gone(e, "another bit rate");
}

/* ---- what is in a coded picture */

/* where the next 00 00 01 begins, or the end */
static const uint8_t *
next_start(const uint8_t *p, const uint8_t *end)
{
	for (; end - p >= 3; p++) {
		if (p[2] > 1) {
			p += 2;                         /* (none of the three can be the first zero) */
		} else if (p[0] == 0 && p[1] == 0 && p[2] == 1) {
			return p;
		}
	}
	return end;
}

bool
iris_next_nal(const uint8_t **at, const uint8_t *end, const uint8_t **nal, uint32_t *bytes)
{
	for (;;) {
		const uint8_t *start = next_start(*at, end), *stop;

		if (start == end) {
			*at = end;
			return false;
		}
		*nal = start + 3;
		stop = next_start(*nal, end);
		*at = stop;
		while (stop > *nal && stop[-1] == 0) {
			stop--;
		}
		*bytes = (uint32_t)(stop - *nal);
		if (*bytes != 0) {
			return true;
		}
	}
}

uint32_t
iris_hevc_record(const uint8_t *vps, uint32_t vps_size, const uint8_t *sps, uint32_t sps_size, const uint8_t *pps,
    uint32_t pps_size, uint8_t *out, uint32_t capacity)
{
	const struct { uint8_t type; const uint8_t *nal; uint32_t size; } sets[3] = {
		{ 32, vps, vps_size }, { 33, sps, sps_size }, { 34, pps, pps_size } };
	/* the parameter set as it is without its emulation prevention: the NAL unit's header (2), the byte of numbers, then the
	 * general profile_tier_level (12), in which zeros are likely */
	uint8_t head[15];
	uint32_t n = 0, zeros = 0, at = 0;

	for (uint32_t i = 0; i < sps_size && n < sizeof(head); i++) {
		if (zeros >= 2 && sps[i] == 3) {
			zeros = 0;
			continue;
		}
		zeros = sps[i] == 0 ? zeros + 1 : 0;
		head[n++] = sps[i];
	}
	if (n < sizeof(head) || vps_size == 0 || pps_size == 0 || vps_size > 0xffff || sps_size > 0xffff || pps_size > 0xffff ||
	    23 + 15 + vps_size + sps_size + pps_size > capacity) {
		return 0;
	}
	out[at++] = 1;
	memcpy(out + at, head + 3, 12);         /* profile space, tier, profile; compatibility and constraint flags; level */
	at += 12;
	out[at++] = 0xf0;                       /* min_spatial_segmentation_idc 0 */
	out[at++] = 0;
	out[at++] = 0xfc;                       /* parallelismType: not said */
	out[at++] = 0xfd;                       /* chroma_format_idc 1 */
	out[at++] = 0xf8;                       /* 8 bits */
	out[at++] = 0xf8;
	out[at++] = 0;                          /* avgFrameRate: not said */
	out[at++] = 0;
	out[at++] = 0x0f;                       /* one temporal layer, nested, lengths of 4 bytes */
	out[at++] = 3;
	for (unsigned i = 0; i < 3; i++) {
		out[at++] = 0x80 | sets[i].type;
		out[at++] = 0;
		out[at++] = 1;
		out[at++] = (uint8_t)(sets[i].size >> 8);
		out[at++] = (uint8_t)sets[i].size;
		memcpy(out + at, sets[i].nal, sets[i].size);
		at += sets[i].size;
	}
	return at;
}
