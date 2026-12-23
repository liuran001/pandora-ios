/*
 * HakiosBattery: the phone's battery as Darwin looks for it, an IOPMPowerSource.
 *
 * powerd finds every service of the class IOPMPowerSource (it calls the first "InternalBattery-0"),
 * listens for its kIOPMMessageBatteryStatusHasChanged and then reads its properties: whether a
 * battery is installed, CurrentCapacity and MaxCapacity (without both it gives up on the battery),
 * whether a charger is connected and charging, voltage, current, cycles, the charger's details.
 * From them it makes the power sources list (IOPSCopyPowerSourcesInfo) and posts its notifications,
 * and everything else follows from that: the status bar's battery, the lock screen's "Charging",
 * the Batteries widget, Settings > Battery.
 *
 * What the values are comes from the audio DSP's battery manager (bsd/dev/board/adsp.c,
 * with adsp=1, unless battmgr=0), by way of bsd/dev/board/battery.c, which calls
 * HakiosBatteryReport() with every reading; the first one makes the service. Nothing here asks
 * the charger anything or tells it anything.
 *
 * As on Apple's newer batteries, CurrentCapacity is the percentage that the fuel gauge shows (and
 * MaxCapacity 100); the charges in mAh are AppleRawCurrentCapacity, AppleRawMaxCapacity (what the
 * gauge has learnt a full charge to be), NominalChargeCapacity and DesignCapacity.
 *
 * How long the charge lasts is said as a fuel gauge of Apple's says it, in minutes: TimeRemaining (-1 while it is
 * not known), and AvgTimeToEmpty and AvgTimeToFull, of which the one that does not apply, or is not known, is 65535.
 * The minutes are battery.c's (board/battery_core.h: the charge at the current averaged over a minute); with
 * battery_time=0 none of the three is there, as before. After the idea of the OnePlus Nord 2 port's piece 0701
 * (frxncyyy/ios-denniz), which found these the keys to say it by; nothing of its code is here.
 *
 * Boot-arg batthealth=1 (2026-12-22, off without it): the battery's pack as well, for Settings > Battery > Battery
 * Health. iOS 27's powerd makes that page's figures from services of the class AppleSmartBatteryPack, one per pack
 * ("ID", counted from 0), when the power source says how many there are ("BatteryPackCount"), and takes a pack's figures
 * from its BatteryData. In it is what the phone's gauge measured and nothing else: the cycles, the capacity it was
 * designed for, the full charge it has learnt, the charge and the voltage now. The pack's dates are not there, because the
 * gauge has none to give (powerd reads the date of manufacture out of a serial of Apple's form, 17 or 18 characters).
 * Neither has it a serial, but powerd keeps no health at all for a pack without one ("Failed to create pack health data":
 * then the page has neither capacity nor state, 2026-12-22): Serial says "unknown", which is what it is. powerd only
 * compares it, to tell a battery that was changed.
 * powerd's "Maximum Capacity" is then NominalChargeCapacity over DesignCapacity, and the pack is not one of Apple's:
 * nothing vouches for it.
 *
 * Boot-arg batt_intel=1 (off without it): publish BatteryData (with a LifetimeData sub-dictionary and real gauge
 * readings) and ChargerData dictionaries on HakiosBattery (IOPMPowerSource). iOS 27's batteryintelligenced checks in
 * -[BatteryAlgorithmsInit init] that BatteryData, ChargerData and BatteryData["LifetimeData"] on IOPMPowerSource are
 * all dictionaries; without them self.smcKeys stays nil and the daemon aborts with NSInvalidArgumentException in a
 * launchd loop. Only values already in hakios_battery_state are reported; missing leaf keys fall back to NSNull in
 * the daemon. Adapted from iola1999/hackios-redmi-k90-annibale (docs/progress/2026-11-23-batteryintelligenced-smc.md,
 * commit 6df923a).
 *
 * Boot-arg batt_intel=2: the same and four more figures the gauge's reading does give, by the names 24A437's readers have:
 * AppleRawBatteryVoltage (SpringBoard, Powerlog), VirtualTemperature (powerd, batteryintelligenced, BatteryAlgorithms: here
 * the gauge's own temperature, the only one there is), UpdateTime (batteryintelligenced, Powerlog: the second of this
 * reading, once the clock is set) and MaximumCapacityPercent (Powerlog: the learnt full charge over the designed one). After
 * UniXNU-fuxi package/ShengBattery.cpp, commit 5e2dcc0 (MIT), without its serial, which is made up, and without BootVoltage,
* which no reader was found for in 24A437 and nobody measured at the start. Nor is AtCriticalLevel said: the gauge gives no such level.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <libkern/c++/OSString.h>
#include <stdarg.h>

extern "C" void loader_log_line(const char *line);     /* (osfmk/arm64/loader_return.c: the log seen while the phone runs) */

static void __printflike(1, 2)
say(const char * format, ...)
{
	char line[200];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	IOLog("%s", line);
}

/* The same as struct hakios_battery_state in bsd/sys/board/input.h, which is not seen from here. */
struct hakios_battery_state {
	uint32_t size;
	int32_t percent_hundredths;
	int32_t voltage_uv;
	int32_t current_ua;             /* more than 0 while the battery takes charge */
	int32_t temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type;
	int32_t usb_voltage_uv, usb_current_ua;
	int32_t minutes_to_empty, minutes_to_full;      /* -1 not known or not what is happening, -2 not to be said */
};

extern "C" void HakiosBatteryReport(const void * state, unsigned size);

class HakiosBattery : public IOPMPowerSource
{
	OSDeclareDefaultStructors(HakiosBattery);

public:
	void report(const struct hakios_battery_state * b);

private:
	void number(const char * key, long long value);
	void flag(const char * key, bool value);
	void object(const char * key, OSObject * value);
};

OSDefineMetaClassAndStructors(HakiosBattery, IOPMPowerSource);

/* (batthealth=1) the pack as powerd looks for it, by the name of Apple's class: it holds properties and does nothing. */
class AppleSmartBatteryPack : public IOService
{
	OSDeclareDefaultStructors(AppleSmartBatteryPack);

public:
	void report(const struct hakios_battery_state * b);
};

OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService);

static HakiosBattery * battery;
static AppleSmartBatteryPack * pack;
static bool batt_intel;
static bool batt_intel_checked;
static bool batt_more;                  /* batt_intel=2 */

static void
put_number(OSDictionary * in, const char * key, long long value)
{
	OSNumber * n = OSNumber::withNumber((unsigned long long) value, 32);

	if (n != NULL) {
		in->setObject(key, n);
		n->release();
	}
}

void
AppleSmartBatteryPack::report(const struct hakios_battery_state * b)
{
	OSDictionary * data = OSDictionary::withCapacity(8);
	OSString * serial = OSString::withCString("unknown");
	int percent = (b->percent_hundredths + 50) / 100;

	if (data == NULL || serial == NULL) {
		OSSafeReleaseNULL(data);
		OSSafeReleaseNULL(serial);
		return;
	}
	data->setObject("Serial", serial);      /* (see the top: no serial, said in a word, or powerd has no health for it) */
	serial->release();
	/* (what is not known, 0 or below, is left out: no figure is better than a wrong one) */
	if (b->cycles > 0) {
		put_number(data, "CycleCount", b->cycles);
	}
	if (b->design_uah > 0) {
		put_number(data, "DesignCapacity", b->design_uah / 1000);
	}
	if (b->full_uah > 0) {
		put_number(data, "NominalChargeCapacity", b->full_uah / 1000);
		put_number(data, "MaxCapacity", b->full_uah / 1000);
	}
	if (b->charge_uah > 0) {
		put_number(data, "RemainingCapacity", b->charge_uah / 1000);
	}
	if (b->voltage_uv > 0) {
		put_number(data, "Voltage", b->voltage_uv / 1000);
	}
	put_number(data, "StateOfCharge", percent < 0 ? 0 : percent > 100 ? 100 : percent);
	setProperty("BatteryData", data);
	data->release();
}

void
HakiosBattery::number(const char * key, long long value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);
	OSNumber * n = OSNumber::withNumber((unsigned long long) value, 32);

	if (symbol != NULL && n != NULL) {
		setPSProperty(symbol, n);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::flag(const char * key, bool value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
	}
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::object(const char * key, OSObject * value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL && value != NULL) {
		setPSProperty(symbol, value);
	}
	OSSafeReleaseNULL(symbol);
}

/*
 * What Darwin calls the charger by (IOPSKeysPrivate.h's kIOPSFamilyCode*, iokit_family_err(sub_iokit_usb, n)),
 * from Linux's POWER_SUPPLY_USB_TYPE_*, as the DSP gives it.
 */
static unsigned
family_code(int usb_type)
{
	switch (usb_type) {
	case 1: return 0xe0004000;      /* SDP, a computer's port: kIOPSFamilyCodeUSBHost */
	case 2: return 0xe0004004;      /* DCP, a charger: kIOPSFamilyCodeUSBChargingPortDedicated */
	case 3: return 0xe0004005;      /* CDP, a computer's charging port: kIOPSFamilyCodeUSBChargingPortDownstream */
	case 5: return 0xe0004009;      /* USB-C: kIOPSFamilyCodeUSBCTypeC */
	case 6: case 7: case 8: return 0xe000400a;      /* USB Power Delivery: kIOPSFamilyCodeUSBCPD */
	default: return 0xe0004007;     /* kIOPSFamilyCodeUSBUnknown */
	}
}

void
HakiosBattery::report(const struct hakios_battery_state * b)
{
	int percent = (b->percent_hundredths + 50) / 100;
	bool charging = b->external && b->status == 1;          /* POWER_SUPPLY_STATUS_CHARGING */

	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	setBatteryInstalled(b->present != 0);
	setExternalConnected(b->external != 0);
	setExternalChargeCapable(b->external != 0);
	setIsCharging(charging);
	flag("FullyCharged", b->external && (b->status == 4 || percent == 100));    /* POWER_SUPPLY_STATUS_FULL */
	flag("AppleRawExternalConnected", b->external != 0);
	setCurrentCapacity((unsigned) percent);
	setMaxCapacity(100);
	/* (the DSP's numbers are signed: one below zero, as a gauge that has not settled may give, is none for powerd, not a
	 * voltage of four billion millivolts) */
	setVoltage((unsigned) (b->voltage_uv > 0 ? b->voltage_uv / 1000 : 0));
	setAmperage(b->current_ua / 1000);
	number("InstantAmperage", b->current_ua / 1000);
	number("Temperature", b->temperature_hundredths);
	if (b->charge_uah > 0) {
		number("AppleRawCurrentCapacity", b->charge_uah / 1000);
	}
	if (b->full_uah > 0) {
		number("AppleRawMaxCapacity", b->full_uah / 1000);
		number("NominalChargeCapacity", b->full_uah / 1000);
	}
	if (b->design_uah > 0) {
		number("DesignCapacity", b->design_uah / 1000);
	}
	if (b->cycles > 0) {
		setCycleCount((unsigned) b->cycles);
	}
	if (b->minutes_to_empty >= -1 && b->minutes_to_full >= -1) {
		/* (battery.c knows at most one of the two at a time) */
		setTimeRemaining(b->minutes_to_empty >= 0 ? b->minutes_to_empty : b->minutes_to_full);
		number("AvgTimeToEmpty", b->minutes_to_empty >= 0 ? b->minutes_to_empty : 65535);
		number("AvgTimeToFull", b->minutes_to_full >= 0 ? b->minutes_to_full : 65535);
	}

	if (b->external) {
		OSDictionary * adapter = OSDictionary::withCapacity(6);
		/* (as the battery's voltage: below zero is none, not a number near 2^64 once cast) */
		long long mv = b->usb_voltage_uv > 0 ? b->usb_voltage_uv / 1000 : 0;
		long long ma = b->usb_current_ua > 0 ? b->usb_current_ua / 1000 : 0;
		OSNumber * n;

		if (adapter != NULL) {
			if ((n = OSNumber::withNumber((unsigned long long) ((mv * ma + 500000) / 1000000), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsWattsKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) ma, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) mv, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsVoltage, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) family_code(b->usb_type), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
				n->release();
			}
			adapter->setObject("IsWireless", kOSBooleanFalse);
			object(kIOPMPSAdapterDetailsKey, adapter);
			adapter->release();
		}
	} else {
		OSDictionary * none = OSDictionary::withCapacity(1);
		OSNumber * n = OSNumber::withNumber(0ULL, 32);    /* kIOPSFamilyCodeDisconnected */

		if (none != NULL && n != NULL) {
			none->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
			object(kIOPMPSAdapterDetailsKey, none);
		}
		OSSafeReleaseNULL(n);
		OSSafeReleaseNULL(none);
	}
	if (pack != NULL) {
		pack->report(b);        /* (before powerd is told to read) */
	}
	if (!batt_intel_checked) {
		uint32_t wanted = 0;

		batt_intel_checked = true;
		/* Boot-arg batt_intel=1 (off without it): BatteryData/LifetimeData/ChargerData for batteryintelligenced. */
		batt_intel = PE_parse_boot_argn("batt_intel", &wanted, sizeof(wanted)) && wanted != 0;
		batt_more = batt_intel && wanted == 2;
		if (batt_intel) {
			say("HakiosBattery: batt_intel=1: publishing BatteryData/LifetimeData/ChargerData on IOPMPowerSource\n");
		}
		if (batt_more) {
			say("HakiosBattery: batt_intel=2: and the raw voltage, the temperature, the time and the capacity left: "
			    "%d mV, %d/100 C, %d of %d mAh\n", b->voltage_uv / 1000, b->temperature_hundredths, b->full_uah / 1000,
			    b->design_uah / 1000);
		}
	}
	if (batt_more) {
		clock_sec_t now = 0;
		clock_usec_t rest = 0;

		if (b->voltage_uv > 0) {
			number("AppleRawBatteryVoltage", b->voltage_uv / 1000);
		}
		number("VirtualTemperature", b->temperature_hundredths);
		if (b->full_uah > 0 && b->design_uah > 0) {
			long long left = ((long long) b->full_uah * 100 + b->design_uah / 2) / b->design_uah;

			number("MaximumCapacityPercent", left > 100 ? 100 : left);
		}
		clock_get_calendar_microtime(&now, &rest);
		if (now > 1700000000) {
			number("UpdateTime", (long long) now);  /* (not the years of a clock nobody has set yet) */
		}
	}
	if (batt_intel) {
		OSDictionary * bdata = OSDictionary::withCapacity(8);
		OSDictionary * lifetime = OSDictionary::withCapacity(2);
		OSDictionary * cdata = OSDictionary::withCapacity(4);

		if (bdata != NULL && lifetime != NULL) {
			bdata->setObject("LifetimeData", lifetime);
			if (b->cycles > 0) {
				put_number(bdata, "CycleCount", b->cycles);
			}
			if (b->design_uah > 0) {
				put_number(bdata, "DesignCapacity", b->design_uah / 1000);
			}
			if (b->full_uah > 0) {
				put_number(bdata, "NominalChargeCapacity", b->full_uah / 1000);
			}
			if (b->voltage_uv > 0) {
				put_number(bdata, "Voltage", b->voltage_uv / 1000);
			}
			put_number(bdata, "StateOfCharge", percent);
			object("BatteryData", bdata);
		}
		OSSafeReleaseNULL(lifetime);
		OSSafeReleaseNULL(bdata);
		if (cdata != NULL) {
			if (b->external) {
				if (b->usb_voltage_uv > 0) {
					put_number(cdata, "ChargingVoltage", b->usb_voltage_uv / 1000);
				}
				if (b->usb_current_ua > 0) {
					put_number(cdata, "ChargingCurrent", b->usb_current_ua / 1000);
				}
			}
			object("ChargerData", cdata);
			cdata->release();
		}
	}
	updateStatus();
}

/* (batthealth=1) The pack, below the battery, there before anybody hears of the battery. */
static void
make_pack(HakiosBattery * on, const struct hakios_battery_state * b)
{
	AppleSmartBatteryPack * made;
	uint32_t wanted = 0;

	if (!PE_parse_boot_argn("batthealth", &wanted, sizeof(wanted)) || wanted == 0) {
		return;
	}
	made = OSTypeAlloc(AppleSmartBatteryPack);
	if (made == NULL || !made->init()) {
		OSSafeReleaseNULL(made);
		return;
	}
	made->setProperty("ID", 0ULL, 32);
	made->report(b);
	if (!made->attach(on)) {
		made->release();
		return;
	}
	made->setName("HakiosBatteryPack");
	if (!made->start(on)) {
		made->detach(on);
		made->release();
		return;
	}
	made->registerService();
	pack = made;
	on->setProperty("BatteryPackCount", 1ULL, 32);
	say("HakiosBattery: batthealth: a pack for powerd: %d cycles, full %d of %d mAh by design\n", b->cycles,
	    b->full_uah / 1000, b->design_uah / 1000);
}

/* With every reading of the battery (bsd/dev/board/battery.c); the first one makes the service. One caller at a time. */
void
HakiosBatteryReport(const void * state, unsigned size)
{
	const struct hakios_battery_state * b = (const struct hakios_battery_state *) state;
	IOService * platform;

	if (size != sizeof(struct hakios_battery_state) || b->size != sizeof(struct hakios_battery_state)) {
		static bool said;

		if (!said) {
			said = true;
			IOLog("HakiosBattery: the battery's state is %u bytes, not %lu: bsd/sys/board/input.h and this file disagree\n",
			    size, sizeof(struct hakios_battery_state));
		}
		return;
	}
	if (battery == NULL) {
		HakiosBattery * made = OSTypeAlloc(HakiosBattery);

		if ((platform = IOService::getPlatform()) == NULL || made == NULL || !made->init()) {
			OSSafeReleaseNULL(made);
			return;
		}
		made->report(b);        /* (the properties are there before anybody finds the service) */
		if (!made->attach(platform)) {
			made->release();
			return;
		}
		made->setName("HakiosBattery");
		if (!made->start(platform)) {
			made->detach(platform);
			made->release();
			return;
		}
		make_pack(made, b);
		made->registerService();
		battery = made;
		say("HakiosBattery: the battery's power source is up: %d%%, %s\n", (b->percent_hundredths + 50) / 100,
		    b->external ? (b->status == 1 ? "charging" : "on a charger, not charging") : "not on a charger");
		return;
	}
	battery->report(b);
}
