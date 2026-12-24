/*
 * /dev/hakios-iris: the phone's hardware video decoder and encoder for Darwin (boot-arg iris=2; bsd/dev/board/iris_device.c).
 * H.264 and HEVC, 8 and 10 bits, a coded picture in, a decoded one out. The node is there only after the unit has come up once in
 * this run; whoever finds no node, or gets an error, decodes in software.
 *
 *   OPEN      a session for a codec and a size. Sessions belong to the process that opened them: they go with it.
 *   SUBMIT    one access unit, in Annex B form (start codes; the parameter sets in front of the first key frame). It is
 *             copied. EAGAIN: no free input buffer within timeout_ms -- take pictures out first.
 *   RECEIVE   the next event, in decoding order: a picture (index), a frame without one, or the end of a drain. EAGAIN: none
 *             within timeout_ms.
 *   PICTURE   the picture's two planes copied to the caller's (luma, then the interleaved chroma), its cropped part alone;
 *             luma 0: not wanted. The index is the unit's again either way.
 *   DRAIN     everything submitted is to come out: HAKIOS_IRIS_LAST is the last event. Then SUBMIT goes on.
 *   CLOSE
 *
 * And the other way round, with iris_enc=1 (H.264) or iris_enc=2 (HEVC too): 8 bits, NV12, no picture out of order.
 *
 *   ENCODES      the value of iris_enc, 0: none of what follows (ENODEV). ENOTTY: a kernel from before it.
 *   ENCODE_OPEN  a session for a codec, a size, a rate, a bit rate and a key frame at least every `gop' pictures
 *   ENCODE       one picture (luma, the interleaved chroma), copied. EAGAIN: no free buffer within timeout_ms -- take what is coded
 *                out first.
 *   CODED        the next coded picture, in Annex B form, a key frame with its parameter sets in front; or a picture the unit made
 *                nothing of (bytes 0), or the end of a drain. EAGAIN: none within timeout_ms.
 *   ENCODE_SET   another bit rate or key frame distance from here on
 *   DRAIN, CLOSE as above; after HAKIOS_IRIS_LAST, ENCODE goes on
 *
 * Calls for one session are made one at a time (a second one waits). Every one of them returns within bounded time; EIO: the
 * session is of no more use (close it), ENXIO: the unit is not (nor will it be in this run).
 */
#ifndef _SYS_HAKIOS_IRIS_H_
#define _SYS_HAKIOS_IRIS_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_IRIS_DEVICE      "/dev/hakios-iris"
#define HAKIOS_IRIS_ABI         1

enum { HAKIOS_IRIS_H264 = 0, HAKIOS_IRIS_HEVC = 1 };

/* RECEIVE's flags */
enum {
	HAKIOS_IRIS_DECODED = 1,        /* index is a picture: PICTURE must be called for it */
	HAKIOS_IRIS_DAMAGED = 2,        /* the unit says the data was damaged (with or without a picture) */
	HAKIOS_IRIS_LAST = 4,           /* a drain is over; no picture, no tag */
	HAKIOS_IRIS_KEY = 8             /* CODED: decoding can begin here; ENCODE: it is to */
};

struct hakios_iris_info {
	uint32_t abi, sessions, sessions_most, input_most;      /* input_most: bytes of an access unit up to 4096 x 2304 */
	uint64_t pictures;                                      /* decoded in this run */
	uint32_t recoveries, interrupts;
	char     version[64];                                   /* the firmware's */
};
struct hakios_iris_open {
	uint32_t codec, width, height;
	uint32_t id;                                            /* out */
	uint32_t input_bytes;                                   /* out: the largest access unit it takes */
	uint32_t reserved;
};
struct hakios_iris_submit {
	uint32_t id, timeout_ms;
	uint64_t data;
	uint32_t bytes, reserved;
	uint64_t tag;                                           /* comes back with the picture */
};
struct hakios_iris_receive {
	uint32_t id, timeout_ms;
	uint32_t index, flags;                                  /* out, as all that follows */
	uint64_t tag;
	uint32_t width, height, depth, reserved;                /* the cropped picture's; depth 8 (NV12) or 10 (P010) */
};
struct hakios_iris_picture {
	uint32_t id, index;
	uint64_t luma, chroma;
	uint32_t luma_stride, chroma_stride;
	uint32_t width, height;                                 /* as RECEIVE said them */
};
struct hakios_iris_session {
	uint32_t id, reserved;
};
struct hakios_iris_encode_open {
	uint32_t codec, width, height;                          /* even sizes, 128 at least */
	uint32_t fps, bitrate, gop;                             /* pictures and bits a second; pictures from key frame to key frame */
	uint32_t profile;                                       /* H.264: profile_idc 66, 77 or 100; HEVC: 1. 0: the unit's choice */
	uint32_t id;                                            /* out */
	uint32_t output_bytes;                                  /* out: the largest coded picture: CODED's capacity */
	uint32_t reserved;
};
struct hakios_iris_encode {
	uint32_t id, timeout_ms;
	uint64_t luma, chroma;
	uint32_t luma_stride, chroma_stride;
	uint32_t flags, reserved;                               /* HAKIOS_IRIS_KEY */
	uint64_t tag;                                           /* comes back with what became of it: a time in us, growing */
};
struct hakios_iris_coded {
	uint32_t id, timeout_ms;
	uint64_t data;
	uint32_t capacity;
	uint32_t bytes, flags, reserved;                        /* out, as the tag */
	uint64_t tag;
};
struct hakios_iris_encode_set {
	uint32_t id, bitrate, gop, reserved;                    /* 0: as it is */
};

#define HAKIOS_IRIS_INFO        _IOR('i', 1, struct hakios_iris_info)
#define HAKIOS_IRIS_OPEN        _IOWR('i', 2, struct hakios_iris_open)
#define HAKIOS_IRIS_SUBMIT      _IOW('i', 3, struct hakios_iris_submit)
#define HAKIOS_IRIS_RECEIVE     _IOWR('i', 4, struct hakios_iris_receive)
#define HAKIOS_IRIS_PICTURE     _IOW('i', 5, struct hakios_iris_picture)
#define HAKIOS_IRIS_DRAIN       _IOW('i', 6, struct hakios_iris_session)
#define HAKIOS_IRIS_CLOSE       _IOW('i', 7, struct hakios_iris_session)
#define HAKIOS_IRIS_ENCODES     _IOR('i', 8, uint32_t)
#define HAKIOS_IRIS_ENCODE_OPEN _IOWR('i', 9, struct hakios_iris_encode_open)
#define HAKIOS_IRIS_ENCODE      _IOW('i', 10, struct hakios_iris_encode)
#define HAKIOS_IRIS_CODED       _IOWR('i', 11, struct hakios_iris_coded)
#define HAKIOS_IRIS_ENCODE_SET  _IOW('i', 12, struct hakios_iris_encode_set)

#endif /* _SYS_HAKIOS_IRIS_H_ */
