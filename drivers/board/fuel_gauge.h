/*
 * A TI bq27z561 fuel gauge in the battery pack, on two of the SoC's pins by hand (board/i2c_gpio.h). Only its standard
 * registers are read, two bytes each, the least significant first; nothing is ever written to it.
 *
 * The registers are the data sheet's, and what a 17 Pro's own Android module has them as (bq27z561.ko in its vendor_boot, table
 * bq27z561_regs). The bus there: qupv3_se5_i2c, GPIO 52 (data) and 53 (clock), the gauge at 0x55 (its device tree overlay);
 * besides Android's driver nobody uses it, so on this system the bus is free.
 *
 * The file that includes this one has i2c_gpio.h before it.
 */
#ifndef HAKIOS_FUEL_GAUGE_H
#define HAKIOS_FUEL_GAUGE_H

#define GAUGE_ADDRESS           0x55
#define GAUGE_TEMPERATURE       0x06            /* tenths of a kelvin */
#define GAUGE_VOLTAGE           0x08            /* mV */
#define GAUGE_CURRENT           0x0c            /* mA, more than 0 while the battery takes charge */
#define GAUGE_LEFT              0x10            /* mAh */
#define GAUGE_FULL              0x12            /* mAh, as it has learnt it */
#define GAUGE_CYCLES            0x2a
#define GAUGE_PERCENT           0x2c
#define GAUGE_DESIGN            0x3c            /* mAh */

struct gauge_reading {
	int percent, mv, ma, temperature_hundredths;
	int left_mah, full_mah, design_mah, cycles;
};

/* two bytes of a register; false: the bus is not at rest, or nobody answers */
static bool
gauge_word(struct i2c_gpio *bus, uint8_t reg, uint32_t *value)
{
	bool good;

	if (!i2c_gpio_take(bus)) {
		return false;
	}
	/* (it holds the clock after the register's number until it has the register: nothing more is said to it before it lets go) */
	good = i2c_gpio_start(bus) && i2c_gpio_write(bus, GAUGE_ADDRESS << 1) && !i2c_gpio_held && i2c_gpio_write(bus, reg) &&
	    !i2c_gpio_held && i2c_gpio_start(bus) && i2c_gpio_write(bus, GAUGE_ADDRESS << 1 | 1) && !i2c_gpio_held;
	if (good) {
		uint8_t low = i2c_gpio_read(bus, true);

		*value = low | (uint32_t)i2c_gpio_read(bus, false) << 8;
		good = !i2c_gpio_held;
	}
	i2c_gpio_stop(bus);
	i2c_gpio_give_back(bus);
	spin_us(100);                   /* (the gauge wants 66 us between two transfers) */
	return good;
}

/* a figure that stands still, read until it says the same twice (there is no checksum) */
static bool
gauge_twice(struct i2c_gpio *bus, uint8_t reg, uint32_t *value)
{
	uint32_t before;

	if (!gauge_word(bus, reg, &before)) {
		return false;
	}
	for (int tries = 0; tries < 4; tries++) {
		if (!gauge_word(bus, reg, value)) {
			return false;
		}
		if (*value == before) {
			return true;
		}
		before = *value;
	}
	return false;
}

/* all of it; false when something was not read. What it reads need not be a battery's: gauge_believed() */
static bool
gauge_read(struct i2c_gpio *bus, struct gauge_reading *g)
{
	uint32_t percent, mv, ma, kelvin, left, full, design, cycles;

	if (!gauge_twice(bus, GAUGE_PERCENT, &percent) || !gauge_twice(bus, GAUGE_TEMPERATURE, &kelvin) ||
	    !gauge_twice(bus, GAUGE_FULL, &full) || !gauge_twice(bus, GAUGE_DESIGN, &design) ||
	    !gauge_twice(bus, GAUGE_CYCLES, &cycles) || !gauge_twice(bus, GAUGE_LEFT, &left) ||
	    !gauge_word(bus, GAUGE_VOLTAGE, &mv) || !gauge_word(bus, GAUGE_CURRENT, &ma)) {
		return false;
	}
	g->percent = (int)percent;
	g->mv = (int)mv;
	g->ma = (int16_t)ma;
	g->temperature_hundredths = (int)kelvin * 10 - 27315;
	g->left_mah = (int)left;
	g->full_mah = (int)full;
	g->design_mah = (int)design;
	g->cycles = (int)cycles;
	return true;
}

static bool
gauge_believed(const struct gauge_reading *g)
{
	return g->percent >= 0 && g->percent <= 100 && g->mv >= 2500 && g->mv <= 5000 && g->temperature_hundredths >= -4000 &&
	    g->temperature_hundredths <= 9000 && g->full_mah >= 500 && g->full_mah <= 20000 && g->left_mah <= g->full_mah + g->full_mah / 10;
}

#endif /* HAKIOS_FUEL_GAUGE_H */
