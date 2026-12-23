/*
 * iris_decoder.h (2026-12-23): one session of the kernel's hardware video decoder (/dev/hakios-iris, boot-arg iris=2;
 * sys/board/iris.h) for vtparavirt.c: samples as an MP4 file has them (NAL units behind their lengths, the parameter sets in an
 * avcC / hvcC record) go in, NV12 or P010 pictures come out into the caller's planes. And the samples since the last key frame,
 * kept so that FFmpeg can take a stream over in its middle when the hardware fails.
 *
 * One thread uses a decoder. No call waits longer than it is told, but for the open (the unit may have to be started: the
 * kernel gives up after some seconds) and the kernel's own bounds (a second).
 */
#ifndef HAKIOS_IRIS_DECODER_H
#define HAKIOS_IRIS_DECODER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { IRIS_GONE = -1, IRIS_DONE = 0, IRIS_LATER = 1 };

struct iris_decoder;
struct iris_event {
	uint32_t index, flags;                  /* HAKIOS_IRIS_DECODED, _DAMAGED, _LAST */
	int64_t frame;                          /* as it was given to iris_decoder_submit */
	uint32_t width, height, depth;
};

/* NULL when there is none to be had; `why' says so in a few words */
struct iris_decoder *iris_decoder_open(bool hevc, uint32_t width, uint32_t height, const uint8_t *record, size_t record_size, char why[96]);
void iris_decoder_close(struct iris_decoder *d);
/* why the last call said IRIS_GONE */
const char *iris_decoder_why(const struct iris_decoder *d);
/* a sample made ready (IRIS_GONE: it is not one, or larger than the unit takes), then given: IRIS_LATER while the unit has no room */
int iris_decoder_prepare(struct iris_decoder *d, const uint8_t *sample, size_t size);
int iris_decoder_submit(struct iris_decoder *d, int64_t frame, unsigned ms);
int iris_decoder_receive(struct iris_decoder *d, struct iris_event *e, unsigned ms);
/* the picture of an event with HAKIOS_IRIS_DECODED copied out (luma NULL: not wanted); once for each, in any case */
int iris_decoder_picture(struct iris_decoder *d, const struct iris_event *e, void *luma, size_t luma_stride, void *chroma, size_t chroma_stride);
/* everything given is to come out; an event with HAKIOS_IRIS_LAST ends it */
int iris_decoder_drain(struct iris_decoder *d);

/* a sample from which decoding can begin: an H.264 IDR picture, any HEVC IRAP picture */
bool iris_sample_is_key(bool hevc, unsigned length_size, const uint8_t *sample, size_t size);
unsigned iris_record_length_size(bool hevc, const uint8_t *record, size_t record_size);

#define IRIS_KEPT_MOST          600
#define IRIS_KEPT_BYTES         (32u << 20)
struct iris_kept { uint8_t *data; uint32_t size; int64_t frame; bool key; };
struct iris_history {
	struct iris_kept *sample;               /* IRIS_KEPT_MOST of them, oldest first */
	unsigned count;
	size_t bytes;
	bool whole;                             /* it begins with a key frame: nothing FFmpeg would miss */
};
/* a sample (malloc'ed; the history's from now on) added. One that no longer fits empties it until the next key frame. */
void iris_history_add(struct iris_history *h, uint8_t *data, uint32_t size, int64_t frame, bool key);
/* what lies before the last key frame dropped, once `waited' says of none of those frames that its picture is still to come */
void iris_history_trim(struct iris_history *h, bool (*waited)(void *context, int64_t frame), void *context);
void iris_history_clear(struct iris_history *h);

#endif
