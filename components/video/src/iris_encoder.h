/*
 * iris_encoder.h (2026-12-24): one session of the kernel's hardware video encoder (/dev/hakios-iris, boot-args iris=2 and
 * iris_enc=1 or 2; sys/board/iris.h) for vtparavirt.c: NV12 pictures go in, Annex B pictures come out, in the same order and one
 * for one (the unit keeps none back). And what the video toolbox needs of such a picture: its NAL units, HEVC's record.
 *
 * One thread uses an encoder. No call waits longer than it is told, but for the open (the unit may have to be started) and the
 * kernel's own bounds (a second).
 */
#ifndef HAKIOS_IRIS_ENCODER_H
#define HAKIOS_IRIS_ENCODER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iris_decoder.h"                       /* IRIS_GONE, IRIS_DONE, IRIS_LATER */

struct iris_encoder;
struct iris_encoder_want {
	bool hevc;
	uint32_t width, height, fps, bitrate, gop, profile;     /* hakios_iris_encode_open's */
};
struct iris_coded {
	const uint8_t *data;                    /* the encoder's, until the next call; NULL: nothing was made of the picture */
	uint32_t bytes;
	bool key, last;                         /* last: a drain is over, no picture */
	int64_t frame;                          /* as it was given to iris_encoder_submit */
};

/* what the kernel encodes: 0 nothing, 1 H.264, 2 HEVC too */
unsigned iris_encoder_level(void);
/* NULL when there is none to be had; `why' says so in a few words */
struct iris_encoder *iris_encoder_open(const struct iris_encoder_want *want, char why[96]);
void iris_encoder_close(struct iris_encoder *e);
/* why the last call said IRIS_GONE */
const char *iris_encoder_why(const struct iris_encoder *e);
/* a picture (copied); its time in us, whatever it is, is made to grow. IRIS_LATER while the unit has no room. */
int iris_encoder_submit(struct iris_encoder *e, const void *luma, size_t luma_stride, const void *chroma, size_t chroma_stride,
    int64_t time_us, bool key, int64_t frame, unsigned ms);
int iris_encoder_coded(struct iris_encoder *e, struct iris_coded *c, unsigned ms);
/* everything given is to come out; a coded picture with `last' ends it */
int iris_encoder_drain(struct iris_encoder *e);
/* 0: as it is */
int iris_encoder_set(struct iris_encoder *e, uint32_t bitrate, uint32_t gop);

/* the next NAL unit of an Annex B stream, without its start code and the zeros behind it; false at the end */
bool iris_next_nal(const uint8_t **at, const uint8_t *end, const uint8_t **nal, uint32_t *bytes);
/* the hvcC record of one VPS, SPS and PPS (ISO 14496-15, 8.3.3.1; 4:2:0, 8 bits, lengths of 4 bytes); its bytes, 0: not possible */
uint32_t iris_hevc_record(const uint8_t *vps, uint32_t vps_size, const uint8_t *sps, uint32_t sps_size, const uint8_t *pps,
    uint32_t pps_size, uint8_t *out, uint32_t capacity);

#endif
