/*
 * popsicle's battery level from its voltage (boot-arg vbat=1), ported 2026-11-23 from the 16.5 kernel's hakios.buttons.c
 * (vbat=1 there), on board/spmi.h.
 *
 * The battery's fuel gauge is not this system's: Android reads it on the SoCCP (PMIC_RTR_SOCCP_APPS), and the audio DSP's
 * battery manager (adsp.c / sm8850_dsp.c battmgr) never opens its channel here. What is left to this system is the PMK8850's
 * voltage ADC ("vadc@9000", qcom,spmi-adc5-gen4: slave 0, peripheral 0x90, its interrupts this system's), and on it the
 * charger PMIC's battery sense channel (pmih010x_vbat_sns_qbg: slave 7 on the second bus = 0x27, channel 0x8f). A conversion
 * is asked for as Linux's qcom-spmi-adc5-gen3.c does (registers in qcom-adc5-gen3-common.h): WRITES, but only to that ADC's
 * request registers, and only through a channel the arbiter says is this system's. From the voltage, a charge estimated on
 * a lithium-ion curve (4.45 V full), averaged slowly, handed to iOS's power source every 10 s (hakios_battery_report(),
 * battery.c). Lines on the loader log: "vbat: ...".
 *
 * (2026-12-14) Whether a charger is there, and whether charge goes in, is no longer assumed ("on a charger, charging"
 * below 100 %, as 16.5 showed it): the cable is read from the charger PMIC's USB input (slave 7 on the second bus,
 * peripheral 0x29, its real-time status at 0x10 -- reads only, through the arbiter's observer), looked at every second
 * between two looks at the battery, a change making a look at once (plug_watch_core.h); and charge going in from the
 * charger's input current, on the ADC with the rest. Why, and what is shown from what: vbat_core.h.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

#include "mmio.h"
#include "spmi.h"
#include "plug_watch_core.h"
#include "vbat_core.h"

static vm_offset_t vbat_tlmm;
#define HAKIOS_TLMM vbat_tlmm
#include "tlmm.h"
#include "i2c_gpio.h"

#define BQ27Z561_SDA            52
#define BQ27Z561_SCL            53
#define BQ27Z561_ADDR           0x55
#define BQ27Z561_DESIGN_UAH     7500000 /* DTB bq,charge-full-design = 0x1d4c (7500 mAh) */
#define BQ27_REG_TEMP           0x06
#define BQ27_REG_VOLT           0x08
#define BQ27_REG_CURR           0x0c
#define BQ27_REG_RM             0x10
#define BQ27_REG_FCC            0x12
#define BQ27_REG_CC             0x2a
#define BQ27_REG_RSOC           0x2c

/* External charge pump / OVP on i2c@a94000 (shared gpio52/53 with bq27z561) */
#define SC8585_ADDR             0x6e    /* driven by sc8581.ko in HyperOS */
#define SC8581_REG_BAT_OVP      0x01    /* bit 7: DIS (0=en); [4:0]: (mV - 4450) / 25 (0x08 = 4650 mV) */
#define SC8581_REG_VUSB_OVP     0x03    /* bit 7: VUSB_OVP_DIS (0=enabled); [3:0]: 0x0f=6.5V, 0x03=14.0V */
#define SC8581_VUSB_OVP_14V     0x03    /* matches popsicle-hyperos.dtb usb-ovp-threshold[1]=14000 mV */
#define SC8581_REG_VBUS_OVP     0x05    /* sc8585 [5:2]: VBUS_OVP (4:1:15000+n*800, 2:1:7500+n*400 mV), [1:0]: OUT_OVP */
#define SC8581_VBUS_OVP_2TO1    0x2e    /* sc8585 2:1: 11.9V VBUS_OVP (0x0b<<2=0x2c) | 5.0V OUT_OVP (0x02) */
#define SC8581_REG_BUS_OCP      0x06    /* bit 7: DIS (0=en); [4:0]: (mA - 2500) / 250 (0x0c = 5500 mA) */
#define SC8581_BUS_OCP_2TO1     0x0c    /* Stage B: 5.5A OCP for 4.8A 2:1 PPS (up from 4.5A) */
#define SC8581_REG_CTRL         0x0b    /* bit 3: OVPGATE, bit 4: WPCGATE, bit 5: ACDRV_MANUAL, bit 7: CHG_EN */
#define SC8581_REG_MODE         0x0e    /* bit 7: WD, bit 3: REG_RST (self-clearing), [2:0]: 0=4:1 1=2:1 2=1:1 */
#define SC8581_REG_OVPGATE_STS  0x0f    /* bit 7: actual OVPGATE status */
#define SC8581_REG_INT_STAT     0x10
#define SC8581_REG_INT_FLAG     0x11
#define SC8581_REG_ADC_CTRL     0x15    /* bit 7: ADC_EN */
#define SC8581_REG_ADC_IBUS     0x17    /* 16-bit BE per ch: 0=IBUS 1=VBUS 2=VUSB 4=IBAT 5=VBAT 6=VOUT */
#define SC8581_BIT_OVPGATE      0x08
#define SC8581_BIT_CHG_EN       0x80
/* Note: hl7603@77 is boost_hl7603 (display/system boost converter), NOT charger OVP - do not touch */

/* Wireless RX IC on i2c@1a8c000 (QUPv3_4 SE3: gpio121 SDA, gpio84 SCL) - 16-bit reg addr, read-only probe */
#define NU1671_SDA              121
#define NU1671_SCL              84
#define NU1671_ADDR             0x34
#define NU1671_REG_INT_LO       0x0020
#define NU1671_REG_INT_HI       0x0021
#define NU1671_REG_RX_STS       0x002f  /* 3 = normal in nuvolta_1671_interrupt_work */
#define NU1671_REG_RX_PWR_MODE  0x232a
#define NU1671_REG_VOUT_SETTED  0x2330
#define NU1671_REG_PWROFF_ERR   0x2350  /* 16-byte shadow block (0x2350..0x235f) */
#define NU1671_REG_VOUT_LO      0x2354
#define NU1671_REG_IOUT_LO      0x2356
#define NU1671_REG_VRECT_LO     0x2358
#define NU1671_REG_TEMP_LO      0x235e
#define NU1671_REG_FASTCHG_STS  0x23c2
#define NU1671_REG_TX_ADAPTER   0x23c3
#define NU1671_REG_TX_MAX_PWR   0x23d0

static LCK_GRP_DECLARE(vbat_lock_group, "hakios-vbat");
static LCK_MTX_DECLARE(a94000_lock, &vbat_lock_group);
static LCK_MTX_DECLARE(chg_state_lock, &vbat_lock_group);

static uint32_t sc8585_want_ovpgate; /* boot-arg ovpgate=0/1/2: default 0, nothing written to the charger; 2 (sc8581 safe OVP subset, never touches CHG_EN) with soccp=2 */
static bool sc8585_present;
static bool sc8585_ovpgate_confirmed;
static bool bq_live_valid;
static int bq_live_volt_mv;
static int bq_live_temp_c;
static int adc_live_volt_mv;

#define ADC_ID                  0x090           /* slave 0, peripheral 0x90: registers 0x9000 of the PMK8850 */
#define ADC_HS                  0x45            /* handshake: 1 = ready */
#define ADC_STATUS1             0x46            /* [7] conversion fault */
#define ADC_EOC_STS             0x4a            /* [0] result slot 0 converted */
#define ADC_EOC_CLR             0x4b
#define ADC_CONV_ERR_CLR        0x4e
#define ADC_SID                 0x4f            /* then 0x50 channel/request, 0x51 timer, 0x52 digital, 0x53 averaging, 0x54 input, 0x55 settle */
#define ADC_PERPH_CH            0x50
#define ADC_DATA0               0x5c
#define ADC_CONV_REQ            0xe5

#define VBAT_SID                0x27            /* the charger PMIC: slave 7 on the second bus */
#define VBAT_CHANNEL            0x8f
#define IIN_CHANNEL             0x17            /* ... its input current (pmih010x_iin) */
#define VPH_SID                 0x01
#define VPH_CHANNEL             0x8e            /* the PMK8850's system supply */
#define VBAT_SECONDS            10

/* the charger PMIC's USB input (autoboot.c cable_in(): 0x11 with the cable in, 0x04 the moment it comes out) */
#define USBIN_ID                0x729           /* slave 7, peripheral 0x29, on the second bus */
#define USBIN_TYPE              0x04            /* 0x02, a charger's block ... */
#define USBIN_SUBTYPE_WANTED    0xc1            /* ... of this subtype: the USB input */
#define USBIN_INT_RT_STS        0x10
#define USBIN_PLUGIN            0x10
#define CABLE_LOOK_MS           1000            /* how often the cable is looked at between two looks at the battery */

static struct hakios_spmi arb;
static uint32_t load_mv = 105;          /* boot-arg vbat_load_mv: the sag under load added back (see vbat_look) */
static uint32_t iin_charging = VBAT_IIN_CHARGING;  /* boot-arg vbat_iin_charging: the input current's code from which charge goes in; 0 = on the cable is charging */
static uint16_t adc_channel;
static vm_offset_t adc_write;
static struct hakios_spmi usbin_arb;    /* the second bus, for the USB input: read only */
static int usbin_channel = -1;          /* its channel there; -1: none, and the cable is not known */

static const char *
adc_read(uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		hakios_spmi_lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&arb, adc_channel), reg, bytes, count);
		hakios_spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

/* one byte to one of the ADC's request registers (no others are ever written) */
static const char *
adc_put(uint8_t reg, uint8_t value)
{
	const char *problem = NULL;

	if (!((reg >= ADC_EOC_CLR && reg <= 0x55) || reg == ADC_CONV_REQ) || reg == 0x4c || reg == 0x4d) {
		return "a register that is not to be written";
	}
	for (int tries = 0; tries < 3; tries++) {
		hakios_spmi_lock();
		problem = hakios_spmi_write(adc_write, reg, value);
		hakios_spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static uint8_t
adc_byte(uint8_t reg)
{
	uint8_t b = 0xff;

	(void)adc_read(reg, &b, 1);
	return b;
}

static void
adc_wait_ms(unsigned ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* One conversion of a channel of a PMIC: its raw code, or -1. */
static int
adc_convert(uint8_t sid, uint8_t channel)
{
	uint8_t c[7], code[2];
	const char *problem = NULL;
	int i;

	if (adc_byte(ADC_STATUS1) & 0x80) {
		/* a fault left by an earlier request: cleared as Linux clears one */
		(void)adc_put(ADC_CONV_ERR_CLR, 1);
		(void)adc_put(ADC_PERPH_CH, 0);
		(void)adc_put(ADC_CONV_REQ, 1);
	}
	for (i = 0; i < 150 && !(adc_byte(ADC_HS) == 1 && adc_byte(ADC_CONV_REQ) == 0); i++) {
		delay_for_interval(100, NSEC_PER_USEC);
	}
	if (i == 150) {
		say("vbat: the ADC is not ready (handshake %#x)\n", adc_byte(ADC_HS));
		return -1;
	}
	if ((problem = adc_read(ADC_SID, c, 7)) != NULL) {
		say("vbat: ADC setup: %s\n", problem);
		return -1;
	}
	c[0] = sid;                                     /* which PMIC, and on which bus */
	c[1] = 0x80;                                    /* a conversion request, on result slot 0 */
	c[2] = 1;                                       /* at once */
	c[3] = (uint8_t)((c[3] & ~0x3c) | 2 << 4 | 2 << 2);     /* absolute calibration, decimation 1360 */
	c[4] = 0x80;                                    /* averaging on, one sample */
	c[5] = channel;
	c[6] = 0;                                       /* settling 15 us */
	for (i = 0; i < 7 && problem == NULL; i++) {
		problem = adc_put((uint8_t)(ADC_SID + i), c[i]);
	}
	if (problem != NULL || (problem = adc_put(ADC_CONV_REQ, 1)) != NULL) {
		say("vbat: ADC request: %s\n", problem);
		return -1;
	}
	for (i = 0; i < 500 && !(adc_byte(ADC_EOC_STS) & 1); i++) {
		if (adc_byte(ADC_STATUS1) & 0x80) {
			say("vbat: ADC conversion fault (status %#x)\n", adc_byte(ADC_STATUS1));
			break;
		}
		adc_wait_ms(1);
	}
	problem = adc_read(ADC_DATA0, code, 2);
	/* the end of conversion cleared, as Linux does: the clear, then a request that only says "clear" */
	(void)adc_put(ADC_EOC_CLR, 1);
	(void)adc_put(ADC_PERPH_CH, 0);
	(void)adc_put(ADC_CONV_REQ, 1);
	if (i >= 500 || problem != NULL) {
		say("vbat: ADC channel %#x/%#x: no result (%s)\n", sid, channel, problem ? problem : "timed out or a fault");
		return -1;
	}
	return code[0] | code[1] << 8;
}

/* a code of a channel with the 1/3 divider (battery, system supply) in microvolts: 1.875 V full scale at 0x70e4 */
static int
adc_microvolts_div3(int code)
{
	return code < 0 || code > 0x7fff ? -1 : (int)((int64_t)code * 1875000 * 3 / 0x70e4);
}

/* Is the USB cable in? 1 in, 0 out, -1 not known (no USB input found at the start, or a read that failed). Reads only. */
static int
vbat_cable(void)
{
	const char *problem = NULL;
	uint8_t rt = 0;

	if (usbin_channel < 0) {
		return -1;
	}
	for (int tries = 0; tries < 3; tries++) {
		hakios_spmi_lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&usbin_arb, (uint32_t)usbin_channel), USBIN_INT_RT_STS, &rt, 1);
		hakios_spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem != NULL ? -1 : (rt & USBIN_PLUGIN) != 0;
}

static uint64_t
vbat_now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* what the looks keep from one to the next (vbat_thread's alone) */
struct vbat_looks {
	int smoothed;                   /* uV, -1: no reading yet */
	int shown;                      /* tenths of a percent, -1: nothing shown yet */
	int cable;                      /* at the last look: 1, 0, -1 */
	struct vbat_charge charge;
	struct plug_watch watch;
};

static bool
i2c_take_recover(struct i2c_gpio *bus, const char *name)
{
	unsigned clocks = 0;

	if (vbat_tlmm == 0) {
		return false;
	}
	if (i2c_gpio_take(bus)) {
		return true;
	}
	if (i2c_gpio_unwedge(bus, &clocks)) {
		say("vbat: %s: unwedged SDA after %u clocks\n", name, clocks);
		return true;
	}
	return false;
}

static bool
i2c_read_regs_bus(struct i2c_gpio *bus, const char *name, uint8_t addr, uint8_t start_reg, uint8_t *buf, unsigned len)
{
	bool ok = false;

	if (!i2c_take_recover(bus, name)) {
		return false;
	}
	i2c_gpio_start(bus);
	ok = i2c_gpio_write(bus, (uint8_t)(addr << 1)) && i2c_gpio_write(bus, start_reg);
	if (ok) {
		i2c_gpio_start(bus);
		ok = i2c_gpio_write(bus, (uint8_t)((addr << 1) | 1));
		if (ok) {
			for (unsigned i = 0; i < len; i++) {
				buf[i] = i2c_gpio_read(bus, i + 1 < len);
			}
		}
	}
	i2c_gpio_stop(bus);
	i2c_gpio_give_back(bus);
	return ok;
}

static bool
a94000_update_bits(uint8_t addr, uint8_t reg, uint8_t mask, uint8_t val)
{
	struct i2c_gpio bus = { .sda = BQ27Z561_SDA, .scl = BQ27Z561_SCL };
	uint8_t cur = 0, next;
	bool ok = false;

	lck_mtx_lock(&a94000_lock);
	if (!i2c_take_recover(&bus, "a94000")) {
		lck_mtx_unlock(&a94000_lock);
		return false;
	}
	i2c_gpio_start(&bus);
	ok = i2c_gpio_write(&bus, (uint8_t)(addr << 1)) && i2c_gpio_write(&bus, reg);
	if (ok) {
		i2c_gpio_start(&bus);
		ok = i2c_gpio_write(&bus, (uint8_t)((addr << 1) | 1));
		if (ok) {
			cur = i2c_gpio_read(&bus, false);
		}
	}
	i2c_gpio_stop(&bus);
	if (ok) {
		next = (uint8_t)((cur & ~mask) | (val & mask));
		i2c_gpio_start(&bus);
		ok = i2c_gpio_write(&bus, (uint8_t)(addr << 1)) &&
		    i2c_gpio_write(&bus, reg) &&
		    i2c_gpio_write(&bus, next);
		i2c_gpio_stop(&bus);
	}
	i2c_gpio_give_back(&bus);
	lck_mtx_unlock(&a94000_lock);
	return ok;
}

static void
dump_hex_regs(const char *tag, uint8_t base_reg, const uint8_t *buf, unsigned len)
{
	for (unsigned off = 0; off < len; off += 8) {
		unsigned n = len - off < 8 ? len - off : 8;
		char line[64];
		unsigned pos = 0;

		line[0] = '\0';
		for (unsigned i = 0; i < n && pos + 4 < sizeof(line); i++) {
			pos += (unsigned)snprintf(line + pos, sizeof(line) - pos, "%02x ", buf[off + i]);
		}
		say("vbat: %s [0x%02x..0x%02x]: %s\n", tag, base_reg + off, base_reg + off + n - 1, line);
	}
}

static void
bq_half_bit(void)
{
	spin_us(10); /* ~50 kHz for TI bq27z561 reliability */
}

static bool
bq_bit(const struct i2c_gpio *bus, bool out)
{
	bool in;

	i2c_gpio_line(bus->sda, out);
	bq_half_bit();
	i2c_gpio_line(bus->scl, true);
	for (unsigned stretched = 0; !i2c_gpio_level(bus->scl) && stretched < 1000; stretched++) {
		bq_half_bit(); /* allow up to 10 ms SCL clock stretching */
	}
	bq_half_bit();
	in = i2c_gpio_level(bus->sda);
	i2c_gpio_line(bus->scl, false);
	return in;
}

static void
bq_start(const struct i2c_gpio *bus)
{
	i2c_gpio_line(bus->sda, true);
	i2c_gpio_line(bus->scl, true);
	bq_half_bit();
	i2c_gpio_line(bus->sda, false);
	bq_half_bit();
	i2c_gpio_line(bus->scl, false);
	bq_half_bit();
}

static void
bq_stop(const struct i2c_gpio *bus)
{
	i2c_gpio_line(bus->sda, false);
	bq_half_bit();
	i2c_gpio_line(bus->scl, true);
	for (unsigned stretched = 0; !i2c_gpio_level(bus->scl) && stretched < 1000; stretched++) {
		bq_half_bit();
	}
	bq_half_bit();
	i2c_gpio_line(bus->sda, true);
	bq_half_bit();
}

static bool
bq_write(const struct i2c_gpio *bus, uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		(void)bq_bit(bus, ((byte >> bit) & 1) != 0);
	}
	return !bq_bit(bus, true);
}

static uint8_t
bq_read(const struct i2c_gpio *bus, bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)((byte << 1) | (bq_bit(bus, true) ? 1 : 0));
	}
	(void)bq_bit(bus, !more);
	return byte;
}

static bool
bq_read_u16_once(const struct i2c_gpio *bus, uint8_t addr, uint8_t reg, uint16_t *out, bool stop_before_read)
{
	bool ok;

	bq_start(bus);
	ok = bq_write(bus, (uint8_t)(addr << 1)) && bq_write(bus, reg);
	if (ok && stop_before_read) {
		bq_stop(bus);
		spin_us(200);
	}
	if (ok) {
		uint8_t lo, hi;

		bq_start(bus);
		ok = bq_write(bus, (uint8_t)((addr << 1) | 1));
		if (ok) {
			lo = bq_read(bus, true);
			hi = bq_read(bus, false);
			*out = (uint16_t)(lo | ((uint16_t)hi << 8));
		}
	}
	bq_stop(bus);
	spin_us(200); /* TI bq27z561 tBUF >= 66 us */
	return ok;
}

static bool
i2c_read_u16_le_retry(const struct i2c_gpio *bus, uint8_t addr, uint8_t reg, uint16_t *out)
{
	for (int tries = 0; tries < 2; tries++) {
		if (bq_read_u16_once(bus, addr, reg, out, false) && *out != 0xffff) {
			return true;
		}
		if (bq_read_u16_once(bus, addr, reg, out, true) && *out != 0xffff) {
			return true;
		}
		spin_us(500);
	}
	return false;
}

static bool
i2c_read_reg16_be_bus(struct i2c_gpio *bus, const char *name, uint8_t addr, uint16_t reg, uint8_t *buf, unsigned len)
{
	bool ok = false;

	if (!i2c_take_recover(bus, name)) {
		return false;
	}
	i2c_gpio_start(bus);
	ok = i2c_gpio_write(bus, (uint8_t)(addr << 1)) &&
	    i2c_gpio_write(bus, (uint8_t)(reg >> 8)) &&
	    i2c_gpio_write(bus, (uint8_t)(reg & 0xff));
	if (ok) {
		i2c_gpio_start(bus);
		ok = i2c_gpio_write(bus, (uint8_t)((addr << 1) | 1));
		if (ok) {
			for (unsigned i = 0; i < len; i++) {
				buf[i] = i2c_gpio_read(bus, i + 1 < len);
			}
		}
	}
	i2c_gpio_stop(bus);
	i2c_gpio_give_back(bus);
	return ok;
}

static bool
i2c_write_reg16_be_u8(struct i2c_gpio *bus, const char *name, uint8_t addr, uint16_t reg, uint8_t val)
{
	bool ok = false;

	if (!i2c_take_recover(bus, name)) {
		return false;
	}
	i2c_gpio_start(bus);
	ok = i2c_gpio_write(bus, (uint8_t)(addr << 1)) &&
	    i2c_gpio_write(bus, (uint8_t)(reg >> 8)) &&
	    i2c_gpio_write(bus, (uint8_t)(reg & 0xff)) &&
	    i2c_gpio_write(bus, val);
	i2c_gpio_stop(bus);
	i2c_gpio_give_back(bus);
	return ok;
}

static void
chg_probe_sc8585(uint32_t ovpgate_mode)
{
	struct i2c_gpio bus = { .sda = BQ27Z561_SDA, .scl = BQ27Z561_SCL };
	uint8_t regs[24];
	bool ok_sc;

	lck_mtx_lock(&a94000_lock);
	ok_sc = i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, 0x00, regs, sizeof(regs));
	lck_mtx_unlock(&a94000_lock);

	if (ok_sc) {
		sc8585_present = true;
		/* In live dump, reg0f bit 7 (0x80) indicates physical OVPGATE status */
		sc8585_ovpgate_confirmed = ((regs[SC8581_REG_OVPGATE_STS] & 0x80) != 0);
		say("vbat: sc8585@6e: OK cfg=%#x/%#x io=%#x/%#x reg0b=%#x (ovpgate_en=%d wpcgate_en=%d chg_en=%d) mode=%#x reg0f=%#x (ovpgate_sts=%d) int=%#x\n",
		    bus.found_cfg[0], bus.found_cfg[1], bus.found_io[0], bus.found_io[1],
		    regs[SC8581_REG_CTRL],
		    (regs[SC8581_REG_CTRL] & SC8581_BIT_OVPGATE) != 0,
		    (regs[SC8581_REG_CTRL] & 0x10) != 0,
		    (regs[SC8581_REG_CTRL] & 0x80) != 0,
		    regs[SC8581_REG_MODE] & 0x07,
		    regs[SC8581_REG_OVPGATE_STS],
		    (regs[SC8581_REG_OVPGATE_STS] & 0x80) != 0,
		    regs[SC8581_REG_INT_STAT]);
		dump_hex_regs("sc8585@6e", 0x00, regs, sizeof(regs));
	} else {
		sc8585_present = false;
		sc8585_ovpgate_confirmed = false;
		say("vbat: sc8585@6e: no ACK on gpio%u/%u (cfg=%#x/%#x io=%#x/%#x)\n",
		    BQ27Z561_SDA, BQ27Z561_SCL, bus.found_cfg[0], bus.found_cfg[1], bus.found_io[0], bus.found_io[1]);
	}

	/*
	 * Verified from sc8581.ko:
	 *   ovpgate=1: set REG_0B bit 3 (OVPGATE_EN) + raise VUSB_OVP (REG_03) 6.5V (0x0f) -> 14V (0x03)
	 *   ovpgate=2: sc8581_init_device() safe OVP subset:
	 *              REG_0E bit3=1 (REG_RST) + 10ms settle, REG_0E bit7=0,
	 *              REG_03 mask 0x8f = 0x03 (VUSB_OVP enabled, 14.0V per DTB),
	 *              REG_0B[5:3]=111, REG_0D[5:3]=101.
	 * Optional boot-arg sc8585_vbus_ovp=<reg05_val> (default untouched) for testing VBUS_OVP if REG_05 trips.
	 * Never touch REG_0B bit 7 (CHG_EN).
	 */
	if (ok_sc && ovpgate_mode != 0) {
		uint32_t bus_ovp_raw = 0;
		bool has_bus_ovp = PE_parse_boot_argn("sc8585_reg05", &bus_ovp_raw, sizeof(bus_ovp_raw)) &&
		    bus_ovp_raw <= 0xff;
		bool already_ready = ((regs[SC8581_REG_OVPGATE_STS] & 0x80) != 0) &&
		    ((regs[SC8581_REG_VUSB_OVP] & 0x8f) == SC8581_VUSB_OVP_14V) &&
		    ((ovpgate_mode >= 2) ? ((regs[SC8581_REG_CTRL] & 0x38) == 0x38)
		    : ((regs[SC8581_REG_CTRL] & SC8581_BIT_OVPGATE) != 0)) &&
		    (!has_bus_ovp || ((regs[SC8581_REG_VBUS_OVP] & 0xfc) == (bus_ovp_raw & 0xfc)));
		bool w = true;
		uint8_t r03 = 0, r05 = 0, r0b = 0, r0d = 0, r0e = 0, r0f = 0, r10 = 0, r11 = 0;

		if (already_ready) {
			sc8585_ovpgate_confirmed = true;
			say("vbat: sc8585@6e: ovpgate=%u already active (skip reset)\n", ovpgate_mode);
			return;
		}

		if (ovpgate_mode >= 2) {
			w = a94000_update_bits(SC8585_ADDR, SC8581_REG_MODE, 0x08, 0x08);
			delay_for_interval(10, NSEC_PER_MSEC);
			w = w &&
			    a94000_update_bits(SC8585_ADDR, SC8581_REG_MODE, 0x80, 0x00) &&
			    a94000_update_bits(SC8585_ADDR, SC8581_REG_VUSB_OVP, 0x8f, SC8581_VUSB_OVP_14V) &&
			    a94000_update_bits(SC8585_ADDR, SC8581_REG_CTRL, 0x38, 0x38) &&
			    a94000_update_bits(SC8585_ADDR, 0x0d, 0x38, 0x28);
		} else {
			w = a94000_update_bits(SC8585_ADDR, SC8581_REG_VUSB_OVP, 0x8f, SC8581_VUSB_OVP_14V) &&
			    a94000_update_bits(SC8585_ADDR, SC8581_REG_CTRL, SC8581_BIT_OVPGATE, SC8581_BIT_OVPGATE);
		}
		if (w && has_bus_ovp) {
			w = a94000_update_bits(SC8585_ADDR, SC8581_REG_VBUS_OVP, 0xfc, (uint8_t)bus_ovp_raw);
		}
		if (w) {
			for (int i = 0; i < 10; i++) {
				delay_for_interval(10, NSEC_PER_MSEC);
				lck_mtx_lock(&a94000_lock);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_VUSB_OVP, &r03, 1);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_VBUS_OVP, &r05, 1);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_CTRL, &r0b, 1);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, 0x0d, &r0d, 1);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_MODE, &r0e, 1);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_OVPGATE_STS, &r0f, 1);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_INT_STAT, &r10, 1);
				(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_INT_FLAG, &r11, 1);
				lck_mtx_unlock(&a94000_lock);
				if ((r0b & SC8581_BIT_OVPGATE) != 0 && (r0f & 0x80) != 0 &&
				    (r03 & 0x8f) == SC8581_VUSB_OVP_14V) {
					break;
				}
				(void)a94000_update_bits(SC8585_ADDR, SC8581_REG_VUSB_OVP, 0x8f, SC8581_VUSB_OVP_14V);
				(void)a94000_update_bits(SC8585_ADDR, SC8581_REG_CTRL, SC8581_BIT_OVPGATE, SC8581_BIT_OVPGATE);
			}
		}
		sc8585_ovpgate_confirmed = w && ((r0b & SC8581_BIT_OVPGATE) != 0) &&
		    ((r0f & 0x80) != 0) && ((r03 & 0x8f) == SC8581_VUSB_OVP_14V);
		say("vbat: sc8585@6e: ovpgate=%u w=%d reg03=%#x reg05=%#x reg0b=%#x reg0d=%#x reg0e=%#x reg0f=%#x int=%#x/%#x -> %s\n",
		    ovpgate_mode, w, r03, r05, r0b, r0d, r0e, r0f, r10, r11,
		    sc8585_ovpgate_confirmed ? "ON (VUSB_OVP=14V)" : "NOT CONFIRMED");
	}
}

static bool
chg_probe_nu1671_snap(const char *why, char *out, size_t out_cap)
{
	struct i2c_gpio bus = { .sda = NU1671_SDA, .scl = NU1671_SCL };
	uint8_t mode = 0, fc_sts = 0, tx_ad = 0, tx_max = 0;
	uint8_t int_lo = 0, int_hi = 0, rx_sts = 0, vset = 0;
	uint8_t err4[4] = { 0 };
	uint8_t vout[2] = { 0 }, iout[2] = { 0 }, vrect[2] = { 0 }, temp[2] = { 0 };
	bool ok_mode, ok_vout, ok_iout, ok_vrect, ok_temp, ok_fc, ok_tx;
	bool ok_i0, ok_i1, ok_rs, ok_vs, ok_e4, ok_ta;

	ok_mode = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_RX_PWR_MODE, &mode, 1);
	if (!ok_mode) {
		say("vbat: nu1671@34 (%s): no ACK on gpio%u/%u (16-bit reg 0x%04x)\n",
		    why ? why : "boot", NU1671_SDA, NU1671_SCL, NU1671_REG_RX_PWR_MODE);
		return false;
	}
	spin_us(100);
	ok_vout = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_VOUT_LO, vout, 2);
	spin_us(100);
	ok_iout = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_IOUT_LO, iout, 2);
	spin_us(100);
	ok_vrect = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_VRECT_LO, vrect, 2);
	spin_us(100);
	ok_temp = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_TEMP_LO, temp, 2);
	spin_us(100);
	ok_fc = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_FASTCHG_STS, &fc_sts, 1);
	spin_us(100);
	ok_ta = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_TX_ADAPTER, &tx_ad, 1);
	spin_us(100);
	ok_tx = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_TX_MAX_PWR, &tx_max, 1);
	spin_us(100);
	ok_i0 = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_INT_LO, &int_lo, 1);
	spin_us(100);
	ok_i1 = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_INT_HI, &int_hi, 1);
	spin_us(100);
	ok_rs = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_RX_STS, &rx_sts, 1);
	spin_us(100);
	ok_vs = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_VOUT_SETTED, &vset, 1);
	spin_us(100);
	ok_e4 = i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_PWROFF_ERR, err4, 4);
	unsigned uvout = (unsigned)(vout[0] | ((unsigned)vout[1] << 8));
	unsigned uiout = (unsigned)(iout[0] | ((unsigned)iout[1] << 8));
	unsigned uvrect = (unsigned)(vrect[0] | ((unsigned)vrect[1] << 8));
	unsigned utemp = (unsigned)(temp[0] | ((unsigned)temp[1] << 8));
	say("vbat: nu1671@34 (%s): 16-bit OK mode=%#x vout=%u(%d) iout=%u(%d) vrect=%u(%d) temp=%u(%d) fc=%#x(%d) ta=%#x(%d) tx=%u(%d) int=%#x/%#x(%d/%d) r2f=%#x(%d) vs=%#x(%d) e50=%02x%02x%02x%02x(%d)\n",
	    why ? why : "boot", mode,
	    uvout, ok_vout, uiout, ok_iout, uvrect, ok_vrect, utemp, ok_temp,
	    fc_sts, ok_fc, tx_ad, ok_ta, tx_max, ok_tx,
	    int_lo, int_hi, ok_i0, ok_i1, rx_sts, ok_rs, vset, ok_vs,
	    err4[0], err4[1], err4[2], err4[3], ok_e4);
	if (out != NULL && out_cap > 0) {
		snprintf(out, out_cap, "m=%x vo=%u io=%u vr=%u t=%u fc=%x ta=%x i=%02x%02x r2f=%x e=%02x%02x%02x%02x",
		    mode, uvout, uiout, uvrect, utemp, fc_sts, tx_ad, int_lo, int_hi, rx_sts,
		    err4[0], err4[1], err4[2], err4[3]);
	}
	return true;
}

static bool
chg_probe_nu1671(const char *why)
{
	return chg_probe_nu1671_snap(why, NULL, 0);
}

bool
hakios_wls_probe_log(const char *why)
{
	if (vbat_tlmm == 0) {
		return false;
	}
	return chg_probe_nu1671_snap(why, NULL, 0);
}

bool
hakios_wls_probe_snap(const char *why, char *out, size_t out_cap)
{
	if (vbat_tlmm == 0) {
		return false;
	}
	return chg_probe_nu1671_snap(why, out, out_cap);
}

/*
 * Exact interrupt-clear command sequence verified from nuvolta_1671.ko
 * (nuvolta_1671_interrupt_work -> rx1671_write(dev, val, reg)):
 *   0x0000 = 0x68, 0x0001 = 0x02, 0x0002 = 0xff, 0x0003 = 0xff, 0x0060 = 0x04
 * Only runs when RX mode == 1 and INT_LO/INT_HI is actually latched.
 */
bool
hakios_wls_clear_int(char *out, size_t out_cap)
{
	struct i2c_gpio bus = { .sda = NU1671_SDA, .scl = NU1671_SCL };
	uint8_t mode = 0, i0_b = 0, i1_b = 0, rs_b = 0;
	uint8_t i0_a = 0, i1_a = 0, rs_a = 0, fc_a = 0;
	uint8_t vo[2] = { 0 }, io[2] = { 0 };
	bool ok;

	if (vbat_tlmm == 0) {
		return false;
	}
	if (!i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_RX_PWR_MODE, &mode, 1) ||
	    mode != 1) {
		return false;
	}
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_INT_LO, &i0_b, 1);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_INT_HI, &i1_b, 1);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_RX_STS, &rs_b, 1);
	if (i0_b == 0 && i1_b == 0) {
		return false;
	}
	ok = i2c_write_reg16_be_u8(&bus, "nu1671@34", NU1671_ADDR, 0x0000, 0x68) &&
	    i2c_write_reg16_be_u8(&bus, "nu1671@34", NU1671_ADDR, 0x0001, 0x02) &&
	    i2c_write_reg16_be_u8(&bus, "nu1671@34", NU1671_ADDR, 0x0002, 0xff) &&
	    i2c_write_reg16_be_u8(&bus, "nu1671@34", NU1671_ADDR, 0x0003, 0xff) &&
	    i2c_write_reg16_be_u8(&bus, "nu1671@34", NU1671_ADDR, 0x0060, 0x04);
	delay_for_interval(50, NSEC_PER_MSEC);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_INT_LO, &i0_a, 1);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_INT_HI, &i1_a, 1);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_RX_STS, &rs_a, 1);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_FASTCHG_STS, &fc_a, 1);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_VOUT_LO, vo, 2);
	(void)i2c_read_reg16_be_bus(&bus, "nu1671@34", NU1671_ADDR, NU1671_REG_IOUT_LO, io, 2);
	unsigned uvo = (unsigned)(vo[0] | ((unsigned)vo[1] << 8));
	unsigned uio = (unsigned)(io[0] | ((unsigned)io[1] << 8));
	say("vbat: nu1671@34 clr_int ok=%d int=%02x%02x->%02x%02x r2f=%x->%x fc=%x vo=%u io=%u\n",
	    ok, i0_b, i1_b, i0_a, i1_a, rs_b, rs_a, fc_a, uvo, uio);
	if (out != NULL && out_cap > 0) {
		snprintf(out, out_cap, "c=%02x%02x>%02x%02x r=%x>%x fc=%x vo=%u io=%u",
		    i0_b, i1_b, i0_a, i1_a, rs_b, rs_a, fc_a, uvo, uio);
	}
	return ok;
}

bool
hakios_chg_ovpgate_on(void)
{
	struct i2c_gpio bus = { .sda = BQ27Z561_SDA, .scl = BQ27Z561_SCL };
	uint8_t regs[16] = { 0 };
	bool ok;

	if (!sc8585_present) {
		if (vbat_tlmm != 0) {
			chg_probe_sc8585(sc8585_want_ovpgate);
		}
		if (!sc8585_present) {
			return false;
		}
	}
	lck_mtx_lock(&a94000_lock);
	ok = i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, 0x00, regs, sizeof(regs));
	lck_mtx_unlock(&a94000_lock);
	if (!ok) {
		return false;
	}
	/* Require OVPGATE physical status (REG_0F bit 7) AND VUSB_OVP threshold >= 11V (REG_03[3:0] != 0x0f) */
	sc8585_ovpgate_confirmed = ((regs[SC8581_REG_OVPGATE_STS] & 0x80) != 0) &&
	    ((regs[SC8581_REG_VUSB_OVP] & 0x80) == 0) &&
	    ((regs[SC8581_REG_VUSB_OVP] & 0x0f) != 0x0f);
	return sc8585_ovpgate_confirmed;
}

bool
hakios_chg_safe_for_hv(int *vbat_mv_out, int *temp_c_out)
{
	bool bq_ok;
	int mv, tc, adc_mv;

	lck_mtx_lock(&chg_state_lock);
	bq_ok = bq_live_valid;
	mv = bq_live_volt_mv;
	tc = bq_live_temp_c;
	adc_mv = adc_live_volt_mv;
	lck_mtx_unlock(&chg_state_lock);
	if (bq_ok) {
		if (vbat_mv_out != NULL) {
			*vbat_mv_out = mv;
		}
		if (temp_c_out != NULL) {
			*temp_c_out = tc;
		}
		return mv >= 3200 && mv < 4420 && tc >= 5 && tc <= 43;
	}
	/* Fallback to verified PMK8850 ADC battery voltage when bq27z561 is unavailable */
	if (vbat_mv_out != NULL) {
		*vbat_mv_out = adc_mv;
	}
	if (temp_c_out != NULL) {
		*temp_c_out = -1;
	}
	return adc_mv >= 3200 && adc_mv < 4400;
}

void
hakios_chg_on_plug(void)
{
	if (vbat_tlmm != 0) {
		chg_probe_sc8585(sc8585_want_ovpgate);
	}
}

void
hakios_chg_dump_fault(const char *why)
{
	say("vbat: chg fault dump (%s)\n", why ? why : "?");
	chg_probe_sc8585(0);
}

static bool
bq27z561_read_state(uint16_t *rsoc, uint16_t *volt_mv, int16_t *curr_ma,
    uint16_t *temp_dk, uint16_t *rm_mah, uint16_t *fcc_mah, uint16_t *cycles,
    const char **fail_why);

bool
hakios_bq_live(int *vbat_mv, int *ibat_ma, int *temp_c)
{
	uint16_t rsoc = 0, mv = 0, tdk = 0, rm = 0, fcc = 0, cyc = 0;
	int16_t ma = 0;
	const char *why = NULL;

	if (!bq27z561_read_state(&rsoc, &mv, &ma, &tdk, &rm, &fcc, &cyc, &why)) {
		return false;
	}
	if (mv < 2500 || mv > 5000 || tdk < 2200 || tdk > 3600) {
		return false;
	}
	if (vbat_mv != NULL) {
		*vbat_mv = (int)mv;
	}
	if (ibat_ma != NULL) {
		*ibat_ma = (int)ma;
	}
	if (temp_c != NULL) {
		*temp_c = ((int)tdk - 2731) / 10;
	}
	return true;
}

bool
hakios_cp_prep_2to1(void)
{
	struct i2c_gpio bus = { .sda = BQ27Z561_SDA, .scl = BQ27Z561_SCL };
	uint8_t r01 = 0, r03 = 0, r05 = 0, r06 = 0, r0b = 0, r0e = 0, r0f = 0, r11 = 0, r15 = 0;
	uint8_t r6c = 0, r6d = 0, r70 = 0, r7c = 0;
	uint8_t adc_buf[16] = { 0 };
	bool w;

	if (!sc8585_present) {
		return false;
	}
	/* Ensure CHG_EN is 0 before reconfiguring mode & thresholds */
	(void)a94000_update_bits(SC8585_ADDR, SC8581_REG_CTRL, SC8581_BIT_CHG_EN, 0x00);

	lck_mtx_lock(&a94000_lock);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, 0x6c, &r6c, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, 0x6d, &r6d, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, 0x70, &r70, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, 0x7c, &r7c, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_ADC_CTRL, adc_buf, sizeof(adc_buf));
	lck_mtx_unlock(&a94000_lock);
	say("vbat: sc8585@6e pre-cp ext 6c=%#x 6d=%#x 70=%#x 7c=%#x r15=%#x r16=%#x\n",
	    r6c, r6d, r70, r7c, adc_buf[0], adc_buf[1]);

	/* Configure verified 2:1 protection thresholds + ADC_EN, keeping CHG_EN=0 */
	w = a94000_update_bits(SC8585_ADDR, SC8581_REG_MODE, 0x80, 0x00) &&         /* WD off */
	    a94000_update_bits(SC8585_ADDR, SC8581_REG_MODE, 0x07, 0x01) &&         /* 2:1 fwd mode */
	    a94000_update_bits(SC8585_ADDR, SC8581_REG_BAT_OVP, 0x9f, 0x08) &&      /* BAT_OVP en, 4650 mV */
	    a94000_update_bits(SC8585_ADDR, SC8581_REG_VUSB_OVP, 0x8f, SC8581_VUSB_OVP_14V) && /* 14.0V */
	    a94000_update_bits(SC8585_ADDR, SC8581_REG_VBUS_OVP, 0x3f, SC8581_VBUS_OVP_2TO1) && /* 11.9V/5.0V */
	    a94000_update_bits(SC8585_ADDR, SC8581_REG_BUS_OCP, 0x9f, SC8581_BUS_OCP_2TO1) && /* BUS_OCP en, 5.5A */
	    a94000_update_bits(SC8585_ADDR, SC8581_REG_CTRL, 0x38, 0x38) &&         /* gates on, CHG_EN unchanged (0) */
	    a94000_update_bits(SC8585_ADDR, SC8581_REG_ADC_CTRL, 0x80, 0x80);       /* ADC_EN=1 */
	delay_for_interval(20, NSEC_PER_MSEC);

	lck_mtx_lock(&a94000_lock);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_BAT_OVP, &r01, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_VUSB_OVP, &r03, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_VBUS_OVP, &r05, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_BUS_OCP, &r06, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_CTRL, &r0b, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_MODE, &r0e, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_OVPGATE_STS, &r0f, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_INT_FLAG, &r11, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_ADC_CTRL, &r15, 1);
	lck_mtx_unlock(&a94000_lock);

	bool ok = w &&
	    ((r01 & 0x9f) == 0x08) &&
	    ((r03 & 0x8f) == SC8581_VUSB_OVP_14V) &&
	    ((r05 & 0x3f) == SC8581_VBUS_OVP_2TO1) &&
	    ((r06 & 0x9f) == SC8581_BUS_OCP_2TO1) &&
	    ((r0b & 0xb8) == 0x38) &&
	    ((r0e & 0x87) == 0x01) &&
	    ((r0f & 0x80) != 0) &&
	    ((r15 & 0x80) != 0);
	say("vbat: sc8585@6e prep_2to1=%d r01=%#x r03=%#x r05=%#x r06=%#x r0b=%#x r0e=%#x r0f=%#x r11=%#x r15=%#x\n",
	    ok, r01, r03, r05, r06, r0b, r0e, r0f, r11, r15);
	return ok;
}

bool
hakios_cp_enable(bool on)
{
	struct i2c_gpio bus = { .sda = BQ27Z561_SDA, .scl = BQ27Z561_SCL };
	uint8_t r03 = 0, r05 = 0, r06 = 0, r0b = 0, r0e = 0, r0f = 0, r11 = 0;

	if (!sc8585_present) {
		return false;
	}
	if (on) {
		/* Re-verify 2:1 mode and all OVP/OCP protections immediately before CHG_EN=1 */
		lck_mtx_lock(&a94000_lock);
		(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_VUSB_OVP, &r03, 1);
		(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_VBUS_OVP, &r05, 1);
		(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_BUS_OCP, &r06, 1);
		(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_MODE, &r0e, 1);
		(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_OVPGATE_STS, &r0f, 1);
		lck_mtx_unlock(&a94000_lock);
		if ((r0e & 0x07) != 0x01 || (r03 & 0x8f) != SC8581_VUSB_OVP_14V ||
		    (r05 & 0x3f) != SC8581_VBUS_OVP_2TO1 || (r06 & 0x9f) != SC8581_BUS_OCP_2TO1 || (r0f & 0x80) == 0) {
			say("vbat: sc8585@6e REFUSE CHG_EN=1 (r03=%#x r05=%#x r06=%#x r0e=%#x r0f=%#x)\n",
			    r03, r05, r06, r0e, r0f);
			return false;
		}
	}
	bool w = a94000_update_bits(SC8585_ADDR, SC8581_REG_CTRL, SC8581_BIT_CHG_EN, on ? SC8581_BIT_CHG_EN : 0x00);
	delay_for_interval(on ? 50 : 10, NSEC_PER_MSEC);
	lck_mtx_lock(&a94000_lock);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_CTRL, &r0b, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_MODE, &r0e, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_OVPGATE_STS, &r0f, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_INT_FLAG, &r11, 1);
	lck_mtx_unlock(&a94000_lock);
	bool ok = w && (((r0b & SC8581_BIT_CHG_EN) != 0) == on) && (!on || r11 == 0);
	if (on && !ok && (r0b & SC8581_BIT_CHG_EN) != 0) {
		/* Fail-closed: never leave CHG_EN=1 if a fault flag appeared */
		(void)a94000_update_bits(SC8585_ADDR, SC8581_REG_CTRL, SC8581_BIT_CHG_EN, 0x00);
	}
	say("vbat: sc8585@6e CHG_EN=%d -> %d (r0b=%#x r0e=%#x r0f=%#x r11=%#x)\n",
	    on, ok, r0b, r0e, r0f, r11);
	return ok;
}

bool
hakios_cp_read_adc(uint16_t raw_out[7], uint8_t *r0b_out, uint8_t *r11_out)
{
	struct i2c_gpio bus = { .sda = BQ27Z561_SDA, .scl = BQ27Z561_SCL };
	uint8_t buf[14] = { 0 };
	uint8_t r0b = 0, r11 = 0;
	bool ok;

	if (!sc8585_present) {
		return false;
	}
	lck_mtx_lock(&a94000_lock);
	ok = i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_ADC_IBUS, buf, sizeof(buf));
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_CTRL, &r0b, 1);
	(void)i2c_read_regs_bus(&bus, "sc8585@6e", SC8585_ADDR, SC8581_REG_INT_FLAG, &r11, 1);
	lck_mtx_unlock(&a94000_lock);
	if (raw_out != NULL) {
		for (int i = 0; i < 7; i++) {
			raw_out[i] = (uint16_t)(((unsigned)buf[i * 2] << 8) | buf[i * 2 + 1]);
		}
	}
	if (r0b_out != NULL) {
		*r0b_out = r0b;
	}
	if (r11_out != NULL) {
		*r11_out = r11;
	}
	return ok;
}

static bool
bq27z561_read_state(uint16_t *rsoc, uint16_t *volt_mv, int16_t *curr_ma,
    uint16_t *temp_dk, uint16_t *rm_mah, uint16_t *fcc_mah, uint16_t *cycles,
    const char **fail_why)
{
	struct i2c_gpio bus = { .sda = BQ27Z561_SDA, .scl = BQ27Z561_SCL };
	uint16_t raw_curr = 0;

	*fail_why = "bus";
	lck_mtx_lock(&a94000_lock);
	if (!i2c_take_recover(&bus, "bq27z561@55")) {
		lck_mtx_unlock(&a94000_lock);
		return false;
	}
	if (!i2c_read_u16_le_retry(&bus, BQ27Z561_ADDR, BQ27_REG_RSOC, rsoc)) {
		*fail_why = "reg_rsoc";
		goto out_fail;
	}
	if (!i2c_read_u16_le_retry(&bus, BQ27Z561_ADDR, BQ27_REG_VOLT, volt_mv)) {
		*fail_why = "reg_volt";
		goto out_fail;
	}
	if (!i2c_read_u16_le_retry(&bus, BQ27Z561_ADDR, BQ27_REG_CURR, &raw_curr)) {
		*fail_why = "reg_curr";
		goto out_fail;
	}
	*temp_dk = 2981;
	*rm_mah = 0;
	*fcc_mah = 0;
	*cycles = 0;
	(void)i2c_read_u16_le_retry(&bus, BQ27Z561_ADDR, BQ27_REG_TEMP, temp_dk);
	(void)i2c_read_u16_le_retry(&bus, BQ27Z561_ADDR, BQ27_REG_RM, rm_mah);
	(void)i2c_read_u16_le_retry(&bus, BQ27Z561_ADDR, BQ27_REG_FCC, fcc_mah);
	(void)i2c_read_u16_le_retry(&bus, BQ27Z561_ADDR, BQ27_REG_CC, cycles);
	i2c_gpio_give_back(&bus);
	lck_mtx_unlock(&a94000_lock);

	*curr_ma = (int16_t)raw_curr;
	if (*rsoc > 100 || *volt_mv < 2500 || *volt_mv > 4700) {
		*fail_why = "range";
		return false;
	}
	if (*fcc_mah < 1000 || *fcc_mah > 12000) {
		*fcc_mah = 0;
		*rm_mah = 0;
	} else if (*rm_mah > *fcc_mah + 200) {
		*rm_mah = *fcc_mah;
	}
	*fail_why = NULL;
	return true;

out_fail:
	i2c_gpio_give_back(&bus);
	lck_mtx_unlock(&a94000_lock);
	return false;
}

/* One look at the battery: the cable, the voltage and the input current, and what iOS is told of them. */
static void
vbat_look(struct vbat_looks *v, unsigned tick)
{
	int cable = vbat_cable(), code, uv;
	int iin, was = v->charge.charging, now, charging, estimate;
	bool changed;
	struct hakios_battery_state s;
	static bool bq_warned, bq_ever_ok;
	uint16_t bq_rsoc = 0, bq_volt = 0, bq_temp = 0, bq_rm = 0, bq_fcc = 0, bq_cyc = 0;
	int16_t bq_curr = 0;
	const char *bq_fail = NULL;

	if (cable < 0 && v->cable >= 0) {
		cable = v->cable;               /* (a read that failed once: the cable as it was, not "not known" for a look) */
	}
	plug_watch_round(&v->watch, cable);

	if (bq27z561_read_state(&bq_rsoc, &bq_volt, &bq_curr, &bq_temp, &bq_rm, &bq_fcc, &bq_cyc, &bq_fail)) {
		bool temp_ok = (bq_temp > 2000 && bq_temp < 4000);
		int temp_h = temp_ok ? ((int32_t)bq_temp * 10 - 27315) : 2500;
		bool recovered = bq_warned;
		/* Handle USB cable, wireless charging (cable==0 && curr > 50 mA), and unknown cable cleanly */
		bool wls_chg = (cable == 0 && bq_curr > 50);
		bool ext = (cable > 0) || wls_chg || (cable < 0 && bq_curr > 20);
		int chg_now = ext && (bq_curr > 20) ? 1 : 0;

		if (recovered) {
			bq_warned = false;
			say("vbat: bq27z561: recovered\n");
		}
		bq_ever_ok = true;
		lck_mtx_lock(&chg_state_lock);
		bq_live_valid = temp_ok;
		bq_live_volt_mv = (int)bq_volt;
		bq_live_temp_c = temp_h / 100;
		lck_mtx_unlock(&chg_state_lock);

		charging = vbat_charge_look(&v->charge, chg_now, ext ? 1 : 0);
		changed = (cable != v->cable) || (charging != was);
		memset(&s, 0, sizeof(s));
		s.size = sizeof(s);
		s.percent_hundredths = (int32_t)bq_rsoc * 100;
		s.voltage_uv = (int32_t)bq_volt * 1000;
		s.current_ua = (int32_t)bq_curr * 1000;
		s.temperature_hundredths = temp_h;
		s.present = 1;
		s.external = ext ? 1 : 0;
		s.status = !ext ? 2 : bq_rsoc >= 100 ? 4 : charging ? 1 : 3;
		s.charge_uah = (int32_t)bq_rm * 1000;
		s.full_uah = (int32_t)bq_fcc * 1000;
		s.design_uah = BQ27Z561_DESIGN_UAH;
		s.cycles = (int32_t)bq_cyc;
		hakios_battery_report(&s);
		if (recovered || tick < 3 || tick % 15 == 0 || changed) {
			say("vbat: bq27z561: soc=%u%% v=%u mV i=%d mA t=%d.%02d C rm=%u/%u mAh cyc=%u cable=%s%s st=%d\n",
			    bq_rsoc, bq_volt, bq_curr,
			    temp_h / 100, (temp_h < 0 ? -temp_h : temp_h) % 100,
			    bq_rm, bq_fcc, bq_cyc,
			    cable > 0 ? "in" : cable == 0 ? "out" : "unknown",
			    wls_chg ? "(wls?)" : "", s.status);
		}
		v->cable = cable;
		return;
	}
	lck_mtx_lock(&chg_state_lock);
	bq_live_valid = false;
	lck_mtx_unlock(&chg_state_lock);
	if (!bq_warned && vbat_tlmm != 0) {
		bq_warned = true;
		say("vbat: bq27z561: %s (why=%s rsoc=%u v=%u i=%d) on gpio%u/%u addr 0x%x, falling back to voltage curve\n",
		    bq_ever_ok ? "read failed" : "no response",
		    bq_fail ? bq_fail : "?", bq_rsoc, bq_volt, bq_curr,
		    BQ27Z561_SDA, BQ27Z561_SCL, BQ27Z561_ADDR);
	}

	code = adc_convert(VBAT_SID, VBAT_CHANNEL);
	uv = adc_microvolts_div3(code);
	iin = adc_convert(VBAT_SID, IIN_CHANNEL);
	if (!(uv > 2500000 && uv < 4700000)) {
		if (tick < 3 || tick % 30 == 0) {
			say("vbat: no usable reading (code %d, %d uV)\n", code, uv);
		}
		return;
	}
	lck_mtx_lock(&chg_state_lock);
	adc_live_volt_mv = uv / 1000;
	lck_mtx_unlock(&chg_state_lock);
	now = vbat_charging_now(cable, iin, iin_charging);
	charging = vbat_charge_look(&v->charge, now, cable);
	changed = cable != v->cable || charging != was;
	/*
	 * A slow average: the voltage dips with each burst of work. Begun anew when the cable or the charging changes: the
	 * cell's voltage steps then (by what the charge current costs in its resistance), and that step is no burst.
	 */
	v->smoothed = v->smoothed < 0 || changed ? uv : (v->smoothed * 7 + uv) / 8;
	/* (11-23) the curve is the cell's resting voltage; under iOS 27's load it reads lower: 3622 mV here when HyperOS's
	 * fuel gauge said 28 % (= 3727 mV on the curve) -> vbat_load_mv (default 105) added before the curve, while the
	 * battery gives charge (vbat_core.h): not while it charges, nor at a look that says it does before that is
	 * believed (the cable just in: the cell already reads high) */
	estimate = vbat_estimate_tenths(v->smoothed / 1000, (int)load_mv, charging || now);
	v->shown = vbat_shown_tenths(v->shown, estimate, charging);
	memset(&s, 0, sizeof(s));
	s.size = sizeof(s);
	s.percent_hundredths = v->shown * 10;
	s.voltage_uv = v->smoothed;
	s.temperature_hundredths = 2500;        /* not measured here */
	s.present = 1;
	s.external = cable != 0;                /* (not known: on the cable, as before) */
	s.status = vbat_status(s.external, charging, v->shown);
	if (!hakios_soccp_battery_speaks()) {   /* (soccp=2: the fuel gauge's own readings, when there are any) */
		hakios_battery_report(&s);
	}
	if (tick < 3 || tick % 30 == 0 || changed) {
		int vph = adc_convert(VPH_SID, VPH_CHANNEL);

		say("vbat: %d mV now (code %#x), %d mV smoothed: %d.%d %% shown (%d.%d %% from the voltage); cable %s, "
		    "charger input code %#x: %s; system supply %d mV\n", uv / 1000, code, v->smoothed / 1000, v->shown / 10,
		    v->shown % 10, estimate / 10, estimate % 10, cable > 0 ? "in" : cable == 0 ? "out" : "not known", iin,
		    s.status == 1 ? "charging" : s.status == 2 ? "on the battery" : s.status == 3 ? "on a charger, not charging" :
		    "full", adc_microvolts_div3(vph) / 1000);
	}
	v->cable = cable;
}

static void
vbat_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct vbat_looks v = { .smoothed = -1, .shown = -1, .cable = -2, .charge = { .charging = -1 } };
	uint8_t is[2] = { 0, 0 };

	plug_watch_reset(&v.watch);
	if (vbat_tlmm != 0) {
		chg_probe_sc8585(sc8585_want_ovpgate);
		chg_probe_nu1671("boot");
	}
	if (adc_read(0x04, is, 2) == NULL) {
		say("vbat: %s: type %#x, subtype %#x; handshake %#x, status %#x\n", "the PMK8850's voltage ADC", is[0], is[1],
		    adc_byte(ADC_HS), adc_byte(ADC_STATUS1));
	}
	for (unsigned tick = 0;; tick++) {
		vbat_look(&v, tick);
		/* until the next look: the cable every CABLE_LOOK_MS, a change looked at at once, and again as the charger starts */
		for (unsigned waited = 0; waited < VBAT_SECONDS * 1000; waited += CABLE_LOOK_MS) {
			delay_for_interval(CABLE_LOOK_MS, NSEC_PER_MSEC);
			if (usbin_channel >= 0 && (plug_watch_look(&v.watch, vbat_cable(), vbat_now_ms()) ||
			    plug_watch_due(&v.watch, vbat_now_ms()))) {
				break;
			}
		}
	}
}

/* the USB input among the second bus's channels, if it is the block the loader reads (a charger's, of the USB input) */
static void
vbat_find_usbin(void)
{
	if (!hakios_spmi_map_bus1(&usbin_arb)) {
		say("vbat: the second SPMI bus is not to be read: whether the cable is in is not known (taken for in)\n");
		return;
	}
	for (uint32_t n = 0; n < usbin_arb.channels; n++) {
		if (SPMI_ID_OF(hakios_spmi_channel_map(&usbin_arb, n)) == USBIN_ID) {
			uint8_t is[2] = { 0, 0 };
			const char *problem;

			hakios_spmi_lock();
			problem = hakios_spmi_read(hakios_spmi_observer(&usbin_arb, n), USBIN_TYPE, is, 2);
			hakios_spmi_unlock();
			if (problem == NULL && is[0] == 0x02 && is[1] == USBIN_SUBTYPE_WANTED) {
				usbin_channel = (int)n;
				say("vbat: channel %u of the second bus is the charger's USB input: the cable is followed\n", n);
				return;
			}
			say("vbat: the charger's USB input (channel %u of the second bus) is type %#x subtype %#x (%s): not read\n", n,
			    is[0], is[1], problem != NULL ? problem : "not the USB input");
			return;
		}
	}
	say("vbat: no channel for the charger's USB input: whether the cable is in is not known (taken for in)\n");
}

void
hakios_vbat_init(void)
{
	uint32_t wanted = 0, soccp = 0;
	thread_t thread;
	bool found = false;

	if (!PE_parse_boot_argn("vbat", &wanted, sizeof(wanted)) || wanted == 0) {
		return;
	}
	PE_parse_boot_argn("vbat_load_mv", &load_mv, sizeof(load_mv));
	load_mv = load_mv > 400 ? 400 : load_mv;
	/* vbat_iin_charging=CODE: the charger's input current code from which charge is taken to go in (vbat_core.h); 0: the
	 * cable in is charging, as before 2026-12-14 */
	PE_parse_boot_argn("vbat_iin_charging", &iin_charging, sizeof(iin_charging));
	iin_charging = iin_charging > 0x7fff ? 0x7fff : iin_charging;
	/* the battery's level only reads: the charger's limits are changed for fast charging alone (soccp=2), or when asked */
	PE_parse_boot_argn("soccp", &soccp, sizeof(soccp));
	if (hakios_board_named("popsicle")) {
		sc8585_want_ovpgate = soccp >= 2 ? 2 : 0;
		PE_parse_boot_argn("ovpgate", &sc8585_want_ovpgate, sizeof(sc8585_want_ovpgate));
	}
	if (hakios_board()->spmi.core == 0 || hakios_board()->spmi.channels == 0) {
		say("vbat: disabled: the SoC file's spmi { } does not say where the arbiter is\n");
		return;
	}
	if (!hakios_spmi_map(&arb) || arb.version >> 28 != 8) {
		/* (the ADC's addresses and the request layout are popsicle's: PMK8850 on an arbiter of version 8) */
		say("vbat: disabled: PMIC arbiter version %#x, not 8\n", arb.version);
		return;
	}
	for (uint32_t n = 0; n < arb.channels; n++) {
		uint32_t map = hakios_spmi_channel_map(&arb, n);

		if (map != 0 && SPMI_ID_OF(map) == ADC_ID) {
			uint32_t owner = hakios_spmi_channel_owner(&arb, n);

			say("vbat: channel %u is the PMK8850's voltage ADC; written by system %u%s\n", n, owner,
			    owner == arb.system ? ", which is us" : "");
			if (owner == arb.system) {
				adc_channel = (uint16_t)n;
				found = true;
			}
		}
	}
	if (!found) {
		say("vbat: the voltage ADC is not this system's to ask: no battery level\n");
		return;
	}
	adc_write = hakios_spmi_map_write(&arb, adc_channel);
	if (adc_write == 0) {
		say("vbat: the ADC's write channel cannot be mapped\n");
		return;
	}
	/* (the gauge's and the charger's I2C pins and addresses above are popsicle's: on another phone those pins are something else, and
	 * vbat_tlmm == 0 leaves all of them alone. pandora's battery and charger: soccp_battery.c) */
	if (hakios_board()->pins.tlmm != 0 && hakios_board_named("popsicle")) {
		vbat_tlmm = ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE);
	}
	vbat_find_usbin();
	if (kernel_thread_start(vbat_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
