/*
 * HakiOS: which scans go on the air when a scan is of the channels asked for alone (boot-arg wifi_scan_fast; drivers/board/pk.c).
 *
 * iOS asks for the channels in batches, and several of its clients ask in turn. A scan asked for again within some seconds is
 * answered with what the last one heard; now that a scan may be of a few channels, "the last one" has to be told a channel at a
 * time, or the second batch would be answered with the first one's networks.
 *
 * After sheng_wifi_air of UniXNU's fuxi port (package/WifiScanPolicy.h at 4310b1b, BSD-2-Clause-Patent).
 *
 * No kernel calls here: workbench/wifi_scan_test.c runs it as it is.
 */
#ifndef HAKIOS_PK_SCAN_H
#define HAKIOS_PK_SCAN_H

#include <stdbool.h>
#include <stdint.h>

#define PK_AIR_CHANNELS 64u

/* when each channel was last scanned (us; 0: not yet). All zero: none was. */
struct pk_air {
	uint64_t every_us;                      /* a scan of every channel */
	uint16_t mhz[PK_AIR_CHANNELS];
	uint64_t at_us[PK_AIR_CHANNELS];
};

/* These channels were scanned (count 0: every one). A channel there is no room for takes the place of the one longest ago. */
static inline void
pk_air_mark(struct pk_air *air, const uint16_t *mhz, unsigned count, uint64_t now_us)
{
	if (count == 0) {
		air->every_us = now_us;
	}
	for (unsigned i = 0; i < count; i++) {
		unsigned place = 0;

		for (unsigned k = 0; k < PK_AIR_CHANNELS; k++) {
			if (air->mhz[k] == mhz[i]) {
				place = k;
				break;
			}
			if (air->at_us[k] < air->at_us[place]) {
				place = k;
			}
		}
		air->mhz[place] = mhz[i];
		air->at_us[place] = now_us;
	}
}

static inline bool
pk_air_within(uint64_t at_us, uint64_t now_us, uint64_t within_us)
{
	return at_us != 0 && now_us >= at_us && now_us - at_us < within_us;
}

/* Whether all of these channels (count 0: every one) were scanned within that time. */
static inline bool
pk_air_recent(const struct pk_air *air, const uint16_t *mhz, unsigned count, uint64_t now_us, uint64_t within_us)
{
	if (pk_air_within(air->every_us, now_us, within_us)) {
		return true;
	}
	for (unsigned i = 0; i < count; i++) {
		unsigned k = 0;

		while (k < PK_AIR_CHANNELS && air->mhz[k] != mhz[i]) {
			k++;
		}
		if (k == PK_AIR_CHANNELS || !pk_air_within(air->at_us[k], now_us, within_us)) {
			return false;
		}
	}
	return count != 0;
}

#endif
