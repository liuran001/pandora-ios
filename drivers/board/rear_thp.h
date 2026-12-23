/*
 * (2026-12-22, pandora) Fingers from the raw frames of the rear screen's touch chip: a FocalTech FT3383 (runtime ID 55 72) that
 * Xiaomi runs in "touch host processing" -- the chip measures its 9 x 14 crossings and the phone works out the fingers. This file
 * is that work, without a kernel in it: goodix.c reads the frames, workbench/touch_rear_thp_test.c runs it on a computer.
 * Integers only.
 *
 * The frame at register 0x01, every number big-endian (struct frame_thp_data of Xiaomi's focaltech_3383/focaltech_core.h, the
 * driver of this phone's rear screen; the offsets are also those HyperOS's libtouchreport1_hal.so takes them from):
 *   0x00  a5 62                     protocol type and version
 *   0x02  u16 frame counter
 *   0x04  u32 checksum              of everything from 0x14 on; 0x0c its complement
 *   0x08  u32 the checksum's length in words of 4 bytes (0x261: the frame is 0x261 * 4 + 20 = 2456 bytes); 0x10 its complement
 *   0x14  u8 saturated, data type, event, noise level, scan mode, scan rate
 *   0x1a  u16 scan frequency, frame number, dropped frames, noise r0..r5, 0x2c this frame's length, 0x2e the next one's
 *   0x30  u8 columns, rows;  0x32 u16 the chip's milliseconds;  0x34 u16, u8, u8 write_cmd_cnt, u8 frame data type, flags, sizes
 *   0x40  s16 [9][14]               the crossings: the row runs along the panel's short side, the column along its long one
 *   0x13c s16 [23], 0x16a s16 [23]  the lines on their own (two self-capacitance scans)
 *   0x848 the chip's own debugging, not read here (the matrix's room is 2056 bytes whatever its size)
 * The crossings are already DIFFERENCES from the chip's own baseline (HyperOS: use_diff_frame=1), positive under a finger. A frame
 * may be read only as far as wanted: the SPI transfer has a CRC of its own over what it carried.
 *
 * What is done with it, and the numbers, are HyperOS's where it has them (odm/firmware/pandora_focal_thp_config.ini, named at each
 * number); the ways are this file's own.
 */
#ifndef _HAKIOS_REAR_THP_H
#define _HAKIOS_REAR_THP_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define THP_ROWS                9               /* hal_row_num: along the panel's 572 */
#define THP_COLS                14              /* hal_col_num: along its 904 */
#define THP_NODES               (THP_ROWS * THP_COLS)
#define THP_LINES               (THP_ROWS + THP_COLS)
#define THP_MATRIX              0x40            /* where the crossings are in a frame */
#define THP_SELF                (THP_MATRIX + 2 * THP_NODES)
#define THP_READ                (THP_SELF + 2 * 2 * THP_LINES)          /* 408: a frame as far as it is of use */
#define THP_FRAME_MOST          3120            /* the vendor driver's FRAME_MAX_SIZE */

#define THP_FINGERS             4
#define THP_WIDTH               904             /* as seen: the cameras at the left */
#define THP_HEIGHT              572

#define THP_DOWN_LEVEL          300             /* touch_down_threshold */
#define THP_UP_LEVEL            200             /* touch_up_threshold_min */
#define THP_AREA_LEVEL          150             /* mc_touch_area_thr: a crossing that is covered */
#define THP_PALM_NODES          35              /* bigarea_peak_cnt: so many covered are a hand */
#define THP_BLOB_NODES          18              /* one finger covers no more: a big thumb 4 x 4 */
#define THP_CUT                 25              /* coor_cal_reduce_level: taken off each crossing before the middle is worked out */
#define THP_FAR                 200             /* max_fly_th_per_frame: pixels a finger moves from one frame to the next */
#define THP_STILL               20              /* first_jitter_lock_dis_min: a finger rests until it has moved so far */
#define THP_SKIP                10              /* skip_boot_on_frame_num: the first frames, only learnt from */
#define THP_NOISY               60              /* (ours) the usual crossing this far from 0: nothing new is believed */
#define THP_PALM_FRAMES         3               /* (ours) ... in so many frames running: a charger lifts all of the panel for one */
#define THP_PALM_MS             700             /* (ours) fingers held where they were so long under a hand: too long for a tap */
#define THP_STUCK_MS            30000           /* (ours) a finger that has not moved for so long is the glass: learnt */
#define THP_DIP_MS              400             /* (ours) deep negative and nothing positive: a baseline taken with a finger on */

enum { THP_FLIP_X = 1, THP_FLIP_Y = 2, THP_TRANSPOSED = 4 };

enum thp_kind { THP_DOWN = 1, THP_MOVE = 2, THP_UP = 3 };       /* as HAKIOS_TOUCH_* */

struct thp_event {
	uint8_t kind, finger;
	uint16_t x, y;                  /* pixels as seen, THP_WIDTH x THP_HEIGHT */
};

struct thp_peak {
	uint8_t node, area;
	int16_t level;
	int32_t x, y;                   /* pixels as seen, times 16 */
};

struct thp {
	uint32_t flags;                 /* THP_FLIP_X ... */
	uint32_t frames;
	int32_t base[THP_NODES];        /* what is left of the glass, times 16 */
	int16_t node[THP_NODES];        /* the last frame, cleaned */
	int noise, highest, covered;    /* of the last frame: the usual crossing's distance from 0, the highest, how many covered */
	bool palm;
	uint8_t palm_frames;
	uint32_t palm_since, dip_since;
	bool dipping;
	struct thp_peak peak[THP_FINGERS];
	unsigned peaks;
	struct {
		bool used, down, moved;
		uint8_t seen, missed;
		uint32_t still_since;
		int32_t x, y;           /* times 16, smoothed */
		int32_t from_x, from_y; /* where it landed */
		int32_t out_x, out_y;   /* last told, pixels */
	} finger[THP_FINGERS];
	uint32_t palms, noisy, relearnt;        /* counted, for the log */
};

static inline uint32_t
thp_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline uint16_t
thp_be16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

/* A frame's first 20 bytes say so themselves: the mark, and the checksum and its length each with their complement. */
static inline bool
thp_header_ok(const uint8_t *f)
{
	return f[0] == 0xa5 && f[1] == 0x62 && (thp_be32(f + 4) ^ thp_be32(f + 12)) == 0xffffffffu &&
	    (thp_be32(f + 8) ^ thp_be32(f + 16)) == 0xffffffffu;
}

/* The checksum over a whole frame (from 0x14 on): every byte, signed, exclusive-ored into 0xa55a, then every one added. */
static inline uint32_t
thp_checksum(const uint8_t *data, uint32_t length)
{
	uint32_t sum = 0xa55a;

	for (uint32_t i = 0; i < length; i++) {
		sum ^= (uint32_t)(int32_t)(int8_t)data[i];
	}
	for (uint32_t i = 0; i < length; i++) {
		sum += (uint32_t)(int32_t)(int8_t)data[i];
	}
	return sum;
}

static inline int
thp_abs(int v)
{
	return v < 0 ? -v : v;
}

/* the middle one of n numbers (n small; the array is sorted) */
static inline int
thp_median(int *v, unsigned n)
{
	for (unsigned i = 1; i < n; i++) {
		int x = v[i];
		unsigned j = i;

		for (; j > 0 && v[j - 1] > x; j--) {
			v[j] = v[j - 1];
		}
		v[j] = x;
	}
	return n & 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

/* A line's own middle taken off it: what a charger puts on all of a line at once. A finger covers less than half of any line. */
static inline void
thp_common_mode(int16_t *d)
{
	int v[THP_COLS];

	for (unsigned c = 0; c < THP_COLS; c++) {
		for (unsigned r = 0; r < THP_ROWS; r++) {
			v[r] = d[r * THP_COLS + c];
		}
		int m = thp_median(v, THP_ROWS);
		for (unsigned r = 0; r < THP_ROWS; r++) {
			d[r * THP_COLS + c] = (int16_t)(d[r * THP_COLS + c] - m);
		}
	}
	for (unsigned r = 0; r < THP_ROWS; r++) {
		for (unsigned c = 0; c < THP_COLS; c++) {
			v[c] = d[r * THP_COLS + c];
		}
		int m = thp_median(v, THP_COLS);
		for (unsigned c = 0; c < THP_COLS; c++) {
			d[r * THP_COLS + c] = (int16_t)(d[r * THP_COLS + c] - m);
		}
	}
}

/* the usual crossing's distance from 0: the middle one of all (fingers cover far fewer than half of them) */
static inline int
thp_noise(const int16_t *d)
{
	uint16_t count[128] = { 0 };
	unsigned sum = 0, i;

	for (i = 0; i < THP_NODES; i++) {
		int a = thp_abs(d[i]) >> 1;

		count[a > 127 ? 127 : a]++;
	}
	for (i = 0; i < 127 && (sum += count[i]) <= THP_NODES / 2; i++) {
	}
	return (int)(2 * i);
}

static inline int
thp_distance(unsigned a, unsigned b)            /* squared, in crossings */
{
	int r = (int)(a / THP_COLS) - (int)(b / THP_COLS), c = (int)(a % THP_COLS) - (int)(b % THP_COLS);

	return r * r + c * c;
}

/* HyperOS's edges (cfg_lcd_*_edge=64, cfg_k_*_edge=510 of 256): no middle of a finger comes nearer the edge than the outermost
 * line's, half a pitch inside; the last 64 pixels are drawn out to the edge. Times 16. */
static inline int32_t
thp_edge(int32_t v, int32_t size)
{
	const int32_t edge = 64 * 16;

	size *= 16;
	if (v < edge) {
		v = edge - (edge - v) * 2;
	} else if (v > size - edge) {
		v = size - edge + (v - (size - edge)) * 2;
	}
	return v < 0 ? 0 : v > size - 16 ? size - 16 : v;
}

/* the finger under a peak: the middle of what is around it and nearer to it than to another peak */
static inline void
thp_middle(struct thp *t, struct thp_peak *p)
{
	int64_t sum = 0, along = 0, across = 0;
	int r0 = p->node / THP_COLS, c0 = p->node % THP_COLS, area = 0, cut = THP_CUT + t->noise;

	for (int r = r0 - 2; r <= r0 + 2; r++) {
		for (int c = c0 - 2; c <= c0 + 2; c++) {
			if (r < 0 || r >= THP_ROWS || c < 0 || c >= THP_COLS) {
				continue;
			}
			unsigned n = (unsigned)(r * THP_COLS + c);
			int w = t->node[n] - cut, mine = thp_distance(n, p->node);
			bool other = false;

			for (unsigned i = 0; i < t->peaks; i++) {
				int its = thp_distance(n, t->peak[i].node);

				other |= &t->peak[i] != p && (its < mine || (its == mine && t->peak[i].level > p->level));
			}
			if (other || w <= 0) {
				continue;
			}
			sum += w;
			along += (int64_t)w * c;
			across += (int64_t)w * r;
			area += t->node[n] >= THP_AREA_LEVEL;
		}
	}
	p->area = (uint8_t)area;
	if (sum == 0) {
		sum = 1;
		along = c0;
		across = r0;
	}
	/* default_mapping_x and _y: the rows' middles at 32 .. 540 of 572, the columns' at 32 .. 871 of 904 */
	int32_t x = 32 * 16 + (int32_t)(along * 839 * 16 / (13 * sum)), y = 32 * 16 + (int32_t)(across * 508 * 16 / (8 * sum));

	x = thp_edge(x, THP_WIDTH);
	y = thp_edge(y, THP_HEIGHT);
	/* xy_flip=1, x_flip=1, y_flip=0: the first row is at the bottom as seen, the first column at the left */
	y = (THP_HEIGHT - 1) * 16 - y;
	p->x = t->flags & THP_FLIP_X ? (THP_WIDTH - 1) * 16 - x : x;
	p->y = t->flags & THP_FLIP_Y ? (THP_HEIGHT - 1) * 16 - y : y;
	p->y = p->y < 0 ? 0 : p->y;
	p->x = p->x < 0 ? 0 : p->x;
}

/* the highest places of the frame, the highest first */
static inline void
thp_peaks(struct thp *t, int level)
{
	const int16_t *d = t->node;

	t->peaks = 0;
	for (unsigned n = 0; n < THP_NODES; n++) {
		int r0 = (int)(n / THP_COLS), c0 = (int)(n % THP_COLS), at;
		bool top = d[n] >= level;

		for (int r = r0 - 1; r <= r0 + 1 && top; r++) {
			for (int c = c0 - 1; c <= c0 + 1; c++) {
				unsigned m = (unsigned)(r * THP_COLS + c);

				if (r >= 0 && r < THP_ROWS && c >= 0 && c < THP_COLS && m != n && (d[m] > d[n] || (d[m] == d[n] && m < n))) {
					top = false;
				}
			}
		}
		if (!top) {
			continue;
		}
		for (at = (int)t->peaks; at > 0 && t->peak[at - 1].level < d[n]; at--) {
			if (at < THP_FINGERS) {
				t->peak[at] = t->peak[at - 1];
			}
		}
		if (at < THP_FINGERS) {
			t->peak[at].node = (uint8_t)n;
			t->peak[at].level = d[n];
			t->peaks += t->peaks < THP_FINGERS;
		}
	}
	/* a second top two crossings from a higher one is a finger of its own only over a valley; one far lower is its shadow */
	for (unsigned i = 1; i < t->peaks;) {
		bool drop = t->peak[i].level * 5 < t->peak[0].level;

		for (unsigned j = 0; j < i && !drop; j++) {
			unsigned a = t->peak[i].node, b = t->peak[j].node;

			if (thp_distance(a, b) <= 8) {
				unsigned mid = (a / THP_COLS + b / THP_COLS) / 2 * THP_COLS + (a % THP_COLS + b % THP_COLS) / 2;

				drop = d[mid] * 4 > t->peak[i].level * 3;
			}
		}
		if (drop) {
			t->peaks--;
			for (unsigned j = i; j < t->peaks; j++) {
				t->peak[j] = t->peak[j + 1];
			}
		} else {
			i++;
		}
	}
	for (unsigned i = 0; i < t->peaks; i++) {
		thp_middle(t, &t->peak[i]);
	}
}

static inline void
thp_start(struct thp *t, uint32_t flags)
{
	memset(t, 0, sizeof(*t));
	t->flags = flags;
}

static inline unsigned
thp_tell(struct thp *t, unsigned i, enum thp_kind kind, struct thp_event *out, unsigned n)
{
	out[n].kind = (uint8_t)kind;
	out[n].finger = (uint8_t)i;
	out[n].x = (uint16_t)t->finger[i].out_x;
	out[n].y = (uint16_t)t->finger[i].out_y;
	return n + 1;
}

/* every finger lifted where it was (the chip reset, the screen off); at most THP_FINGERS events */
static inline unsigned
thp_release(struct thp *t, struct thp_event *out)
{
	unsigned n = 0;

	for (unsigned i = 0; i < THP_FINGERS; i++) {
		if (t->finger[i].used && t->finger[i].down) {
			n = thp_tell(t, i, THP_UP, out, n);
		}
		t->finger[i].used = false;
	}
	return n;
}

static inline bool
thp_fingers_on(const struct thp *t)
{
	for (unsigned i = 0; i < THP_FINGERS; i++) {
		if (t->finger[i].used) {
			return true;
		}
	}
	return false;
}

#define THP_EVENTS_MOST         (2 * THP_FINGERS)

/* One frame (its first THP_READ bytes, thp_header_ok()), read at `ms`: what the fingers did, at most THP_EVENTS_MOST events. */
static inline unsigned
thp_frame(struct thp *t, const uint8_t *frame, uint32_t ms, struct thp_event *out)
{
	int16_t raw[THP_NODES];
	int lowest = 0, down_level, highest = 0;
	unsigned n = 0;
	bool taken[THP_FINGERS] = { false }, matched[THP_FINGERS] = { false };

	for (unsigned r = 0; r < THP_ROWS; r++) {
		for (unsigned c = 0; c < THP_COLS; c++) {
			unsigned at = t->flags & THP_TRANSPOSED ? c * THP_ROWS + r : r * THP_COLS + c;

			raw[r * THP_COLS + c] = (int16_t)thp_be16(frame + THP_MATRIX + 2 * at);
		}
	}
	/* the first frames: their mean is the glass (0, if they are the differences they are taken for) */
	if (t->frames < THP_SKIP) {
		t->frames++;
		for (unsigned i = 0; i < THP_NODES; i++) {
			t->base[i] += ((int32_t)raw[i] * 16 - t->base[i]) / (int32_t)t->frames;
		}
		return 0;
	}
	t->frames++;
	t->covered = 0;
	for (unsigned i = 0; i < THP_NODES; i++) {
		int v = raw[i] - t->base[i] / 16;

		t->node[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
		t->covered += v >= THP_AREA_LEVEL;
	}

	/* a hand: before the lines' middles are taken off, which would hide it. The fingers stay where they were for longer than a tap
	   takes, then lift; nothing lands until it has gone */
	if (t->covered > THP_PALM_NODES) {
		if (!t->palm) {
			if (++t->palm_frames < THP_PALM_FRAMES) {
				return 0;       /* (nothing to be seen in this one) */
			}
			t->palm = true;
			t->palm_since = ms;
			t->palms++;
		}
		t->dipping = false;
		if (ms - t->palm_since < THP_PALM_MS) {
			return 0;
		}
		if (ms - t->palm_since >= THP_STUCK_MS) {
			goto learn;             /* (a cover, a table: the glass is like that now) */
		}
		return thp_release(t, out);
	}
	t->palm_frames = 0;
	if (t->palm) {
		if (t->covered > THP_PALM_NODES / 4) {
			return 0;               /* (on its way off) */
		}
		t->palm = false;
		if (ms - t->palm_since < THP_PALM_MS) {
			t->palm = true;         /* (a slap: still no tap) */
			return 0;
		}
		return thp_release(t, out);
	}

	thp_common_mode(t->node);
	t->noise = thp_noise(t->node);
	for (unsigned i = 0; i < THP_NODES; i++) {
		highest = t->node[i] > highest ? t->node[i] : highest;
		lowest = t->node[i] < lowest ? t->node[i] : lowest;
	}
	t->highest = highest;
	if (t->noise > THP_NOISY) {
		t->noisy++;             /* (what is down stays; a frame like this neither moves nor lifts it, unless it goes on) */
	}
	down_level = THP_DOWN_LEVEL + 6 * t->noise;
	thp_peaks(t, THP_UP_LEVEL + 2 * t->noise);

	/* each finger the nearest peak, the nearest pair of all first */
	for (;;) {
		int64_t best = (int64_t)(THP_FAR * 16) * (THP_FAR * 16);
		int bf = -1, bp = -1;

		for (unsigned f = 0; f < THP_FINGERS; f++) {
			for (unsigned p = 0; p < t->peaks; p++) {
				if (!t->finger[f].used || matched[f] || taken[p]) {
					continue;
				}
				int64_t dx = t->peak[p].x - t->finger[f].x, dy = t->peak[p].y - t->finger[f].y;

				if (dx * dx + dy * dy < best) {
					best = dx * dx + dy * dy;
					bf = (int)f;
					bp = (int)p;
				}
			}
		}
		if (bf < 0) {
			break;
		}
		matched[bf] = taken[bp] = true;
		const struct thp_peak *p = &t->peak[bp];
		int32_t dx = p->x - t->finger[bf].from_x, dy = p->y - t->finger[bf].from_y;

		t->finger[bf].missed = 0;
		if (!t->finger[bf].down) {
			if (p->level < down_level) {
				t->finger[bf].used = false;     /* (a spike of one frame) */
				continue;
			}
			/* down in two frames running: told where it is now */
			t->finger[bf].down = true;
			t->finger[bf].x = t->finger[bf].from_x = p->x;
			t->finger[bf].y = t->finger[bf].from_y = p->y;
			t->finger[bf].out_x = p->x / 16;
			t->finger[bf].out_y = p->y / 16;
			t->finger[bf].still_since = ms;
			n = thp_tell(t, (unsigned)bf, THP_DOWN, out, n);
			continue;
		}
		if (!t->finger[bf].moved && (int64_t)dx * dx + (int64_t)dy * dy < (int64_t)(THP_STILL * 16) * (THP_STILL * 16)) {
			if (ms - t->finger[bf].still_since >= THP_STUCK_MS) {
				goto learn;
			}
			continue;
		}
		t->finger[bf].moved = true;
		t->finger[bf].x += (p->x - t->finger[bf].x) * 3 / 4;
		t->finger[bf].y += (p->y - t->finger[bf].y) * 3 / 4;
		if (thp_abs(t->finger[bf].x / 16 - t->finger[bf].out_x) >= 2 || thp_abs(t->finger[bf].y / 16 - t->finger[bf].out_y) >= 2) {
			t->finger[bf].out_x = t->finger[bf].x / 16;
			t->finger[bf].out_y = t->finger[bf].y / 16;
			t->finger[bf].still_since = ms;
			n = thp_tell(t, (unsigned)bf, THP_MOVE, out, n);
		} else if (ms - t->finger[bf].still_since >= THP_STUCK_MS) {
			goto learn;
		}
	}
	for (unsigned f = 0; f < THP_FINGERS; f++) {
		if (!t->finger[f].used || matched[f]) {
			continue;
		}
		if (t->finger[f].down && t->finger[f].missed < (t->noise > THP_NOISY ? 12 : 1)) {
			t->finger[f].missed++;
			continue;
		}
		t->finger[f].used = false;
		if (t->finger[f].down) {
			n = thp_tell(t, f, THP_UP, out, n);
		}
	}
	/* new ones: high enough, no larger than a finger, in a quiet frame */
	for (unsigned p = 0; p < t->peaks; p++) {
		if (taken[p] || t->peak[p].level < down_level || t->peak[p].area > THP_BLOB_NODES || t->noise > THP_NOISY) {
			continue;
		}
		for (unsigned f = 0; f < THP_FINGERS; f++) {
			if (!t->finger[f].used) {
				memset(&t->finger[f], 0, sizeof(t->finger[f]));
				t->finger[f].used = true;
				t->finger[f].x = t->peak[p].x;
				t->finger[f].y = t->peak[p].y;
				break;
			}
		}
	}

	/* the glass, followed slowly while nothing is near it; taken at once when it was learnt with a finger on and that has gone */
	if (!thp_fingers_on(t) && highest < THP_UP_LEVEL / 2) {
		if (lowest <= -THP_UP_LEVEL && t->noise <= THP_NOISY) {
			if (!t->dipping) {
				t->dipping = true;
				t->dip_since = ms;
			} else if (ms - t->dip_since >= THP_DIP_MS) {
				goto learn;
			}
		} else {
			t->dipping = false;
			for (unsigned i = 0; i < THP_NODES; i++) {
				t->base[i] += ((int32_t)raw[i] * 16 - t->base[i]) / 32;
			}
		}
	} else {
		t->dipping = false;
	}
	return n;

learn:
	for (unsigned i = 0; i < THP_NODES; i++) {
		t->base[i] = (int32_t)raw[i] * 16;
	}
	t->relearnt++;
	t->palm = t->dipping = false;
	return n + thp_release(t, out + n);
}

#endif
