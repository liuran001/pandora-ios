/*
 * The six-axis device motion an iPhone's motion processor works out, and the report it sends it in (boot-arg
 * motion_fusion=1, hid_fusion.h): plain arithmetic, for backboardd's library and for workbench/fusion_report_test.c.
 *
 * From UniXNU-fuxi (UniXNU__UniXNU-fuxi, package/fuxi-sensord.m, FuxiSpuFusionV3 and fusion6*(), commits f4c8e28 and
 * 78f01e4, as of 32ce3ba; MIT), where it drives Measure's level on a Xiaomi 13 with 24A446. Changed here: the time
 * between two samples is measured in microseconds, a pause starts the filter again, both sensors come in one sample, and
 * gravity is compared with the attitude after the turn, not before it (which led by 1.4 degrees in a quick turn at 50 Hz).
 *
 * The layout was read again in OUR CoreMotion (24A437), CLSensorFusionServiceSPU::populateDeviceMotion, 0x1a8408a08:
 *   the size          by the type, from the table at 0x1a87ec700: type 1 5, type 2 108, types 3 and 4 60 bytes; any
 *                     other size is "Bad device motion report"
 *   0  type           3: six axes (no compass)
 *   1  status         16 bits, taken as they are (0x1a84090dc). CoreMotion takes bits 3, 4, 6, 8 and 14 apart
 *                     (0x1a8409e3c); 8 is "initialized". 0x0304 is what fuxi sends (the K90's port: 0x0100)
 *   4  sequence       64 bits, "clientID" in CoreMotion's log
 *   0xc  quaternion   x y z w, 32-bit floats; made a unit again by CoreMotion
 *   0x1c rotation     rad/s, three floats (0x1a84090b4)
 *   0x28 acceleration the user's own, without gravity, in g, three floats (0x1a84090a4)
 *   0x34 extra        8 bytes, handed on; 0 here
 * Which of the two vectors is which: the order CoreMotion logs them in (0x1a840951c). Gravity is not in the report:
 * CoreMotion works it out of the quaternion (0x1a840acdc) as fusion_gravity() does, and as components/sensors/motion.m.
 *
 * The axes are Darwin's on both sides: the kernel has turned them already (hw.sensors.sample), and motion.m takes them
 * from there unturned as well.
 */
#ifndef HAKIOS_FUSION_REPORT_H
#define HAKIOS_FUSION_REPORT_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define FUSION_REPORT_TYPE      3
#define FUSION_REPORT_STATUS    0x0304
#define FUSION_GAIN             1.5f    /* how hard gravity pulls the attitude back (1/s) */
#define FUSION_PAUSE_US         500000  /* a gap this long: the attitude is found anew */

struct __attribute__((packed)) fusion_report {
	uint8_t type;
	uint16_t status;
	uint8_t pad;
	uint64_t sequence;
	float q[4];                     /* x y z w */
	float rotation[3];
	float acceleration[3];
	uint64_t extra;
};
_Static_assert(sizeof(struct fusion_report) == 60, "CoreMotion 24A437 takes a type 3 report of 60 bytes only");

struct fusion {
	float q[4];                     /* x y z w: the device's attitude */
	uint64_t time_us;               /* of the last sample */
	uint64_t sequence;
	bool begun;
};

/* Gravity on the device's axes for an attitude, as CoreMotion works it out: flat, face up is (0, 0, -1). */
static inline void
fusion_gravity(const float q[4], float g[3])
{
	g[0] = 2 * (q[1] * q[3] - q[0] * q[2]);
	g[1] = -2 * (q[0] * q[3] + q[1] * q[2]);
	g[2] = 2 * (q[0] * q[0] + q[1] * q[1]) - 1;
}

/* The attitude that has gravity where the accelerometer has it, turned about the vertical by nothing. */
static inline void
fusion_seed(struct fusion *f, const float a[3], float length)
{
	float x = a[0] / length, y = a[1] / length, w = 1 - a[2] / length;

	if (w < 1e-4f) {                /* flat on its face */
		f->q[0] = 1;
		f->q[1] = f->q[2] = f->q[3] = 0;
	} else {
		float n = sqrtf(x * x + y * y + w * w);

		f->q[0] = -y / n;
		f->q[1] = x / n;
		f->q[2] = 0;
		f->q[3] = w / n;
	}
	f->begun = true;
}

/* The attitude turned by W (rad/s, the device's axes) for DT seconds. False: it came apart, and begins anew. */
static inline bool
fusion_turn(struct fusion *f, const float w[3], float dt)
{
	const float *p = f->q;
	float q[4], n;

	q[0] = p[0] + 0.5f * dt * (p[3] * w[0] + p[1] * w[2] - p[2] * w[1]);
	q[1] = p[1] + 0.5f * dt * (p[3] * w[1] + p[2] * w[0] - p[0] * w[2]);
	q[2] = p[2] + 0.5f * dt * (p[3] * w[2] + p[0] * w[1] - p[1] * w[0]);
	q[3] = p[3] - 0.5f * dt * (p[0] * w[0] + p[1] * w[1] + p[2] * w[2]);
	n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	if (!(n > 1e-6f)) {
		f->begun = false;
		return false;
	}
	for (int i = 0; i < 4; i++) {
		f->q[i] = q[i] / n;
	}
	return true;
}

/*
 * One sample: gravity's pull in milli-g and the rates in milli-rad/s, read at TIME_US. False: no attitude yet (thrown or
 * shaken from the first sample on), and nothing in OUT.
 */
static inline bool
fusion_step(struct fusion *f, const int mg[3], const int mrad[3], uint64_t time_us, struct fusion_report *out)
{
	float a[3], r[3], pull[3], g[3], length, dt;

	for (int i = 0; i < 3; i++) {
		a[i] = mg[i] / 1000.0f;
		r[i] = mrad[i] / 1000.0f;
	}
	length = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
	if (f->begun && (time_us <= f->time_us || time_us - f->time_us >= FUSION_PAUSE_US)) {
		f->begun = false;
	}
	if (!f->begun) {
		if (length < 0.3f || length > 3) {
			return false;
		}
		fusion_seed(f, a, length);
		dt = 0;
	} else {
		dt = (time_us - f->time_us) / 1e6f;
	}
	f->time_us = time_us;
	/* turned by the rates; then pulled towards where the accelerometer has gravity, believed only while it says about 1 g */
	if (!fusion_turn(f, r, dt)) {
		return false;
	}
	if (length >= 0.6f && length <= 1.4f) {
		float m[3] = { a[0] / length, a[1] / length, a[2] / length };

		fusion_gravity(f->q, g);
		pull[0] = FUSION_GAIN * (m[1] * g[2] - m[2] * g[1]);
		pull[1] = FUSION_GAIN * (m[2] * g[0] - m[0] * g[2]);
		pull[2] = FUSION_GAIN * (m[0] * g[1] - m[1] * g[0]);
		if (!fusion_turn(f, pull, dt)) {
			return false;
		}
	}
	fusion_gravity(f->q, g);
	memset(out, 0, sizeof(*out));
	out->type = FUSION_REPORT_TYPE;
	out->status = FUSION_REPORT_STATUS;
	out->sequence = ++f->sequence;
	for (int i = 0; i < 4; i++) {
		out->q[i] = f->q[i];
	}
	for (int i = 0; i < 3; i++) {
		out->rotation[i] = r[i];
		out->acceleration[i] = a[i] - g[i];
	}
	return true;
}

/* A client's "ReportInterval" in microseconds that wants reports: not 0, not "none yet" (-1), not one of the numbers for off. */
static inline bool
fusion_wanted(long long asked)
{
	return asked > 0 && asked < 60000000;
}

#endif /* HAKIOS_FUSION_REPORT_H */
