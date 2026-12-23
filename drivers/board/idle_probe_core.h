/*
 * What the idle measurement (board/idle_probe.c) reckons with: the phone's power from the charger's and the fuel gauge's
 * figures, the mean of a stretch of them and how sure it is. Nothing of the hardware here: workbench/idle_probe_test.c.
 */
#ifndef HAKIOS_IDLE_PROBE_CORE_H
#define HAKIOS_IDLE_PROBE_CORE_H

/* of what goes into the USB port, this much comes out of the charger (taken, not measured: the same for every line, so the
 * differences between lines do not depend on it while the port gives all it may) */
#define IDLE_CHARGER_PERCENT    90
#define IDLE_CABLE_MV           4000            /* the port's voltage with a cable in (board/soccp_battery.c) */

struct idle_sum {
	uint32_t n;
	int64_t sum;                            /* mW */
	uint64_t squares;                       /* mW^2 */
	int64_t in, battery;                    /* mW each: into the port; into the battery (less than 0: out of it) */
};

/* what the phone itself uses, mW: what comes in less what the battery takes (ma less than 0: what it gives is added) */
static inline int32_t
idle_phone_mw(int32_t in_mv, int32_t in_ma, int32_t mv, int32_t ma)
{
	int64_t in = in_mv >= IDLE_CABLE_MV ? (int64_t)in_mv * in_ma / 1000 : 0;

	return (int32_t)(in * IDLE_CHARGER_PERCENT / 100 - (int64_t)mv * ma / 1000);
}

static inline void
idle_add(struct idle_sum *s, int32_t in_mv, int32_t in_ma, int32_t mv, int32_t ma)
{
	int64_t mw = idle_phone_mw(in_mv, in_ma, mv, ma);

	s->n++;
	s->sum += mw;
	s->squares += (uint64_t)(mw * mw);
	s->in += in_mv >= IDLE_CABLE_MV ? (int64_t)in_mv * in_ma / 1000 : 0;
	s->battery += (int64_t)mv * ma / 1000;
}

static inline int32_t
idle_mean(const struct idle_sum *s)
{
	return s->n != 0 ? (int32_t)(s->sum / (int64_t)s->n) : 0;
}

static inline uint32_t
idle_root(uint64_t v)
{
	uint64_t r = 0;

	for (uint64_t bit = 1ull << 31; bit != 0; bit >>= 1) {
		if ((r + bit) * (r + bit) <= v) {
			r += bit;
		}
	}
	return (uint32_t)r;
}

/* how far the mean may be off, by how much the readings scatter (two standard errors), mW */
static inline uint32_t
idle_doubt(const struct idle_sum *s)
{
	int64_t mean = idle_mean(s);
	uint64_t square;

	if (s->n < 2) {
		return 9999;
	}
	square = s->squares / s->n;
	square = square > (uint64_t)(mean * mean) ? square - (uint64_t)(mean * mean) : 0;
	return 2 * idle_root(square / (s->n - 1));
}

/*
 * A change's worth: the phone's power while it was made against the mean of the stretches before and after it, so that a phone that
 * cools (or a battery that fills) in the meantime is not taken for the change's doing. `doubt' is of the difference: the
 * readings' scatter, or half of what the stretches without it differ by, whichever is more.
 */
static inline int32_t
idle_worth(const struct idle_sum *before, const struct idle_sum *with, const struct idle_sum *after, uint32_t *doubt)
{
	int32_t b = idle_mean(before), a = idle_mean(after), drift = (b > a ? b - a : a - b) / 2;
	uint32_t scatter = idle_doubt(with) + MAX(idle_doubt(before), idle_doubt(after)) / 2;

	*doubt = MAX(scatter, (uint32_t)drift);
	return idle_mean(with) - (b + a) / 2;
}

#endif /* HAKIOS_IDLE_PROBE_CORE_H */
