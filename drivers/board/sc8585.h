/*
 * Southchip's SC8585, the charge pump of a 17 Pro: it takes the charger's voltage and halves it into the battery with twice the
 * current (it can do a quarter and one to one as well: not used here). It hangs on the fuel gauge's bus at 0x6e.
 *
 * The registers, their steps and the order they are written in are Xiaomi's sc8581.c and sc8581_reg.h (GPL-2.0,
 * github.com/xiaomi-onyx-dev/android_kernel_xiaomi_sm8735, 09a5a27), held against this phone's own sc8581.ko; the thresholds are its
 * device tree's (sc8585_master@6e) or stricter. What is done differently, on purpose:
 *   - its watchdog is ON while it charges (theirs is off): a kernel that stops talking to it stops the charging within 5 s
 *   - it is never reset, and the bits of its gates in front of the port (0x0b, 0x38) are never written: they carry the phone's own
 *     supply, and work as the boot loader left them
 *   - every protection is read back before the pump is switched on
 *
 * The file that includes this one has i2c_gpio.h and time.h before it.
 */
#ifndef HAKIOS_SC8585_H
#define HAKIOS_SC8585_H

#define SC8585_ADDRESS          0x6e
#define SC8585_ID_REGISTER      0x6e
#define SC8585_ID               0x85
#define SC8585_CONTROL          0x0b            /* bit 7: the pump is on */
#define SC8585_ON               0x80
#define SC8585_UCP              0x07            /* bit 7: no guard against too little current from the port */
#define SC8585_UCP_OFF          0x80
#define SC8585_TIMERS           0x0d            /* [5:3] how long a start may take, [2:0] the watchdog */
#define SC8585_START_5S         (5u << 3)
#define SC8585_WATCHDOG_5S      4u
#define SC8585_ADC_CONTROL      0x15
#define SC8585_ADC_FIRST        0x17
#define SC8585_FAULTS           0x13

/* what is read of it at once */
struct sc8585_look {
	int bus_ma, bus_mv, usb_mv, out_mv, battery_mv, die_c;
	uint8_t status, control, faults;
};

static inline bool
sc8585_read(struct i2c_gpio *bus, uint8_t reg, uint8_t *to, unsigned count)
{
	bool good;

	if (!i2c_gpio_take(bus)) {
		return false;
	}
	good = i2c_gpio_start(bus) && i2c_gpio_write(bus, SC8585_ADDRESS << 1) && !i2c_gpio_held && i2c_gpio_write(bus, reg) &&
	    !i2c_gpio_held && i2c_gpio_start(bus) && i2c_gpio_write(bus, SC8585_ADDRESS << 1 | 1) && !i2c_gpio_held;
	for (unsigned i = 0; good && i < count; i++) {
		to[i] = i2c_gpio_read(bus, i + 1 < count);
		good = !i2c_gpio_held;
	}
	i2c_gpio_stop(bus);
	i2c_gpio_give_back(bus);
	spin_us(100);                   /* (the gauge on the same bus wants 66 us between two transfers) */
	return good;
}

static inline bool
sc8585_write(struct i2c_gpio *bus, uint8_t reg, uint8_t value)
{
	bool good;

	if (!i2c_gpio_take(bus)) {
		return false;
	}
	good = i2c_gpio_start(bus) && i2c_gpio_write(bus, SC8585_ADDRESS << 1) && !i2c_gpio_held && i2c_gpio_write(bus, reg) &&
	    !i2c_gpio_held && i2c_gpio_write(bus, value) && !i2c_gpio_held;
	i2c_gpio_stop(bus);
	i2c_gpio_give_back(bus);
	spin_us(100);
	return good;
}

/* these bits of a register made so, and read back: true only when it says so itself */
static inline bool
sc8585_set(struct i2c_gpio *bus, uint8_t reg, uint8_t mask, uint8_t value)
{
	for (int tries = 0; tries < 3; tries++) {
		uint8_t is;

		if (!sc8585_read(bus, reg, &is, 1)) {
			continue;
		}
		if ((is & mask) == value) {
			return true;
		}
		(void)sc8585_write(bus, reg, (uint8_t)((is & ~mask) | value));
	}
	return false;
}

static inline bool
sc8585_there(struct i2c_gpio *bus)
{
	uint8_t id = 0;

	return sc8585_read(bus, SC8585_ID_REGISTER, &id, 1) && id == SC8585_ID;
}

/*
 * Everything set for 2:1, the pump off, its measuring on. 0: done, and read back; else the register that did not take it.
 * (sc8581_init_device() and sc8581_init_protection(CP_MODE_DIV2).)
 */
static inline int
sc8585_prepare(struct i2c_gpio *bus)
{
	static const struct { uint8_t reg, mask, value; } set[] = {
		{ SC8585_CONTROL, SC8585_ON, 0 },
		{ 0x01, 0x9f, (4600 - 4450) / 25 },             /* the battery over 4600 mV: off (theirs: 4700, for the 4.52 V tables) */
		{ 0x03, 0x0f, (14000 - 11000) / 1000 },         /* the port over 14 V */
		{ 0x05, 0x3f, (12000 - 7500) / 400 << 2 | (5000 - 4800) / 200 },        /* its input over 12 V, its output over 5 V */
		{ 0x06, 0x9f, (4050 - 2100) / 150 },            /* its input over 4.05 A (theirs: 5.5) */
		{ SC8585_UCP, 0xb0, 1u << 4 },                  /* too little from the port for 5 ms: off (the cable is out) */
		{ 0x08, 0x87, (600 - 200) / 100 },              /* its middle over and under twice its output */
		{ 0x09, 0x87, (350 - 50) / 50 },
		{ 0x0c, 0x7b, (600 - 180) / 60 << 3 | 3 },      /* 600 kHz */
		{ SC8585_TIMERS, 0x3f, SC8585_START_5S },       /* (the watchdog off until the pump is on) */
		{ 0x0e, 0x87, 1 },                              /* 2:1, alone */
		{ 0x42, 0xff, 0x82 },                           /* (theirs for this chip, without a word on what it is) */
		{ 0x16, 0xff, 0 },                              /* all of the measuring's channels ... */
		{ SC8585_ADC_CONTROL, 0xc1, 0x80 },             /* ... all the time */
	};

	for (unsigned i = 0; i < sizeof(set) / sizeof(set[0]); i++) {
		if (!sc8585_set(bus, set[i].reg, set[i].mask, set[i].value)) {
			return set[i].reg != 0 ? set[i].reg : 0xff;
		}
	}
	return 0;
}

/* what it measures and how it is */
static inline bool
sc8585_look(struct i2c_gpio *bus, struct sc8585_look *l)
{
	uint8_t adc[18], state[2];

	if (!sc8585_read(bus, SC8585_ADC_FIRST, adc, sizeof(adc)) || !sc8585_read(bus, 0x0a, state, 2) ||
	    !sc8585_read(bus, SC8585_FAULTS, &l->faults, 1)) {
		return false;
	}
#define SC8585_ADC(n)   ((int)adc[2 * (n)] << 8 | adc[2 * (n) + 1])
	l->bus_ma = SC8585_ADC(0) * 1875 / 1000;
	l->bus_mv = SC8585_ADC(1) * 625 / 100;
	l->usb_mv = SC8585_ADC(2) * 625 / 100;
	l->out_mv = SC8585_ADC(4) * 125 / 100;
	l->battery_mv = SC8585_ADC(5) * 125 / 100;
	l->die_c = (SC8585_ADC(8) & 0x1ff) / 2;
#undef SC8585_ADC
	l->status = state[0];
	l->control = state[1];
	return true;
}

#endif /* HAKIOS_SC8585_H */
