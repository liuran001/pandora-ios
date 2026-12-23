/*
 * Host tests of the device motion report (userland/userland/src/fusion_report.h): read back at the offsets CoreMotion 24A437
 * reads it at (CLSensorFusionServiceSPU::populateDeviceMotion, 0x1a8408a08), and the attitude followed through turns whose
 * end is known.
 */
#include <stdio.h>
#include <stdlib.h>

#include "../userland/userland/src/fusion_report.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* what CoreMotion makes of a report: its own offsets, not the struct's */
struct sample {
	float q[4], acceleration[3], rotation[3];
	uint16_t status;
	uint64_t client;
};

static bool
coremotion(const uint8_t *b, size_t size, struct sample *s)
{
	static const uint64_t sizes[4] = { 5, 108, 60, 60 };    /* 0x1a87ec700 */
	uint8_t kind = (uint8_t)(b[0] - 1);

	if (kind > 3 || sizes[kind] != size || b[0] != 3) {
		return false;
	}
	memcpy(&s->status, b + 1, 2);
	memcpy(&s->client, b + 4, 8);
	memcpy(s->q, b + 0xc, 16);
	memcpy(s->rotation, b + 0x1c, 12);
	memcpy(s->acceleration, b + 0x28, 12);
	return true;
}

static bool
near(float a, float b, float by)
{
	return fabsf(a - b) <= by;
}

/* a phone turned from ATTITUDE by RATE (rad/s, its own axes), for SECONDS, sampled 50 times a second */
static void
turn(struct fusion *f, float q[4], const float rate[3], float seconds, uint64_t *us, struct sample *last)
{
	for (int i = 0; i < (int)(seconds * 50 + 0.5f); i++) {
		int mg[3], mrad[3];
		float g[3];
		struct fusion_report r;

		for (int k = 0; k < 20; k++) {  /* the truth, in steps of a millisecond */
			float d[4], n, h = 0.0005f;

			d[0] = q[0] + h * (q[3] * rate[0] + q[1] * rate[2] - q[2] * rate[1]);
			d[1] = q[1] + h * (q[3] * rate[1] + q[2] * rate[0] - q[0] * rate[2]);
			d[2] = q[2] + h * (q[3] * rate[2] + q[0] * rate[1] - q[1] * rate[0]);
			d[3] = q[3] - h * (q[0] * rate[0] + q[1] * rate[1] + q[2] * rate[2]);
			n = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2] + d[3] * d[3]);
			for (int j = 0; j < 4; j++) {
				q[j] = d[j] / n;
			}
		}
		fusion_gravity(q, g);
		for (int j = 0; j < 3; j++) {
			mg[j] = (int)lroundf(g[j] * 1000);
			mrad[j] = (int)lroundf(rate[j] * 1000);
		}
		*us += 20000;
		CHECK(fusion_step(f, mg, mrad, *us, &r), "no report in a turn");
		CHECK(coremotion((const uint8_t *)&r, sizeof(r), last), "CoreMotion would refuse the report");
	}
}

int
main(void)
{
	struct fusion f = { 0 };
	struct fusion_report r;
	struct sample s;
	uint64_t us = 1000000;
	float q[4] = { 0, 0, 0, 1 }, g[3], still[3] = { 0 }, left[3] = { 0, 0, (float)M_PI / 2 }, up[3] = { (float)M_PI / 2, 0, 0 };
	const int flat[3] = { 0, 0, -1000 }, rest[3] = { 0 }, thrown[3] = { 0, 0, -50 }, pushed[3] = { 200, 0, -1000 }, rates[3] = { 100, -200, 300 };

	/* thrown from the first sample on: nothing to say yet */
	CHECK(!fusion_step(&f, thrown, rest, us, &r), "an attitude out of nothing");

	/* flat, face up: no turn at all, no acceleration of the user's; the first report's number is 1 */
	CHECK(fusion_step(&f, flat, rates, us += 20000, &r) && coremotion((uint8_t *)&r, sizeof(r), &s), "flat: no report");
	CHECK(near(s.q[3], 1, 1e-4f) && near(s.acceleration[2], 0, 1e-4f), "flat: q.w %f, z %f", s.q[3], s.acceleration[2]);
	CHECK(near(s.rotation[0], 0.1f, 1e-6f) && near(s.rotation[1], -0.2f, 1e-6f) && near(s.rotation[2], 0.3f, 1e-6f), "the rates moved");
	CHECK(s.status == 0x0304 && (s.status & 0x100) && !(s.status & 0x4058) && s.client == 1, "status %#x, number %llu", s.status,
	    (unsigned long long)s.client);
	CHECK(!coremotion((uint8_t *)&r, 52, &s), "the K90's older size taken");

	/* pushed to the right: the user's acceleration, +x */
	CHECK(fusion_step(&f, pushed, rest, us += 20000, &r) && r.acceleration[0] > 0.18f && r.acceleration[0] < 0.21f, "pushed: %f",
	    r.acceleration[0]);

	/* every first attitude has gravity where the accelerometer has it */
	for (int x = -10; x <= 10; x += 5) for (int y = -10; y <= 10; y += 5) for (int z = -10; z <= 10; z += 5) {
		struct fusion n = { 0 };
		int mg[3] = { x * 100, y * 100, z * 100 };
		float l = sqrtf(x * x + y * y + z * z) / 10;

		if (l < 0.3f) {
			continue;
		}
		CHECK(fusion_step(&n, mg, rest, 1, &r), "no first attitude");
		fusion_gravity(n.q, g);
		CHECK(near(g[0], x / 10.0f / l, 2e-3f) && near(g[1], y / 10.0f / l, 2e-3f) && near(g[2], z / 10.0f / l, 2e-3f),
		    "first attitude of %d %d %d: gravity %f %f %f", x, y, z, g[0], g[1], g[2]);
	}

	/* a quarter turn to the left on the table: yaw +90 degrees (Apple's: counter-clockwise positive); then held */
	memset(&f, 0, sizeof(f));
	fusion_step(&f, flat, rest, us += 20000, &r);
	turn(&f, q, left, 1, &us, &s);
	CHECK(near(s.q[2], sinf((float)M_PI / 4), 0.01f) && near(s.q[3], cosf((float)M_PI / 4), 0.01f), "yaw: q %f %f %f %f", s.q[0], s.q[1],
	    s.q[2], s.q[3]);
	turn(&f, q, still, 1, &us, &s);
	/* then its top lifted until it stands: pitch +90 degrees, gravity to its foot, (0, -1, 0) */
	turn(&f, q, up, 1, &us, &s);
	fusion_gravity(s.q, g);
	CHECK(near(g[0], 0, 0.02f) && near(g[1], -1, 0.02f) && near(g[2], 0, 0.02f), "stood up: gravity %f %f %f", g[0], g[1], g[2]);
	CHECK(near(s.acceleration[0], 0, 0.03f) && near(s.acceleration[1], 0, 0.03f) && near(s.acceleration[2], 0, 0.03f),
	    "an acceleration out of a turn: %f %f %f", s.acceleration[0], s.acceleration[1], s.acceleration[2]);

	/* a rate that is wrong at rest (0.02 rad/s) does not tip the phone over: held within a degree by gravity */
	{
		int bias[3] = { 20, 0, 0 }, stand[3] = { 0, -1000, 0 };

		for (int i = 0; i < 3000; i++) {
			fusion_step(&f, stand, bias, us += 20000, &r);
		}
		fusion_gravity(f.q, g);
		CHECK(near(g[1], -1, 2e-3f) && fabsf(g[2]) < 0.0175f, "tipped by a bias: %f %f", g[1], g[2]);
	}

	/* a pause: the attitude is found anew, not turned by the rate of before it */
	CHECK(fusion_step(&f, flat, rates, us += 3000000, &r) && near(r.q[3], 1, 1e-4f), "after a pause: q.w %f", r.q[3]);

	CHECK(!fusion_wanted(-1) && !fusion_wanted(0) && !fusion_wanted(0xffffffffLL) && !fusion_wanted(0x7fffffff) && fusion_wanted(10000),
	    "who asks");
	printf(failures ? "fusion_report_test: %d failed\n" : "fusion_report_test: passed\n", failures);
	return failures != 0;
}
