/*
 * AppleSmartBattery and its family: the phone's battery as iOS 27 looks for it on an iPhone Duo.
 *
 *   AppleSmartBatteryManager
 *     AppleSmartBattery (IOPMPowerSource): both packs together
 *       AppleSmartBatteryPack, ID 0 and 1: what each pack's own gauge says
 *         AppleSmartBatteryBank, BankID 0 (the cells of a pack are in one row)
 *           AppleSmartBatteryCell, CellID 0
 *       AppleChargerData, ID 0
 *
 * An iPhone Duo has two packs (number-of-battery-packs in its device tree), and so has this phone. powerd (Battery Health),
 * batteryintelligenced and thermalmonitord read each pack's and bank's BatteryData. The names are those of
 * com.apple.driver.AppleSmartBatteryManagerEmbedded; a value that this phone's gauges do not have is left out, not made up.
 *
 * powerd finds every service of the class IOPMPowerSource (it calls the first "InternalBattery-0"),
 * listens for its kIOPMMessageBatteryStatusHasChanged and then reads its properties: whether a
 * battery is installed, CurrentCapacity and MaxCapacity (without both it gives up on the battery),
 * whether a charger is connected and charging, voltage, current, cycles, the charger's details.
 * From them it makes the power sources list (IOPSCopyPowerSourcesInfo) and posts its notifications,
 * and everything else follows from that: the status bar's battery, the lock screen's "Charging",
 * the Batteries widget, Settings > Battery.
 *
 * What the values are comes from the audio DSP's battery manager over PMIC_RTR_ADSP_APPS
 * (bsd/dev/star/zeta_adsp.c, with adsp=1), by way of bsd/dev/star/zeta_battery.c, which
 * calls ZetaBatteryReport() with every reading; the first one makes the service's values.
 * The service itself is made at boot by ZetaBatteryStart() (from zeta_battery_init) with
 * empty BatteryData/ChargerData dictionaries, because batteryintelligenced may look for the power
 * source before the DSP's first reading arrives.
 *
 * As on Apple's newer batteries, CurrentCapacity is the percentage that the fuel gauge shows (and
 * MaxCapacity 100); the charges in mAh are AppleRawCurrentCapacity, AppleRawMaxCapacity (what the
 * gauge has learnt a full charge to be), NominalChargeCapacity and DesignCapacity.
 *
 * The DSP reports the battery current positive while the battery takes charge, as Darwin's
 * Amperage is (measured: it falls to 0 as the battery fills up on a charger).
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

/* The same as struct zeta_battery_state in bsd/sys/zeta_battery.h, which is not seen from here. */
struct zeta_battery_state {
	uint32_t size;
	int32_t percent_hundredths;
	int32_t voltage_uv;
	int32_t current_ua;             /* negative while the battery takes charge */
	int32_t temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type;
	int32_t usb_voltage_uv, usb_current_ua;
};

extern "C" void ZetaBatteryReport(const void * state, unsigned size);
extern "C" bool ZetaBatteryStart(void);

class AppleSmartBattery : public IOPMPowerSource
{
	OSDeclareDefaultStructors(AppleSmartBattery);

public:
	void report(const struct zeta_battery_state * b);
	IOReturn setProperties(OSObject * wanted) override;
	void placeholders(void);

private:
	void number(const char * key, long long value);
	void flag(const char * key, bool value);
	void object(const char * key, OSObject * value);
	void dicts(int32_t cycles);
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource);

class AppleSmartBatteryPack : public IOService {
	OSDeclareDefaultStructors(AppleSmartBatteryPack);
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService);

class AppleSmartBatteryBank : public IOService {
	OSDeclareDefaultStructors(AppleSmartBatteryBank);
};
OSDefineMetaClassAndStructors(AppleSmartBatteryBank, IOService);

class AppleSmartBatteryCell : public IOService {
	OSDeclareDefaultStructors(AppleSmartBatteryCell);
};
OSDefineMetaClassAndStructors(AppleSmartBatteryCell, IOService);

/*
 * The part check. In an iPhone Duo a chip in each pack proves to iOS that the pack is an original one; powerd gives no battery health
 * without it. This phone's packs have no such chip: these two stand for it and say that the packs are the phone's own.
 */
class AppleAuthCPRelay : public IOService {
	OSDeclareDefaultStructors(AppleAuthCPRelay);
};
OSDefineMetaClassAndStructors(AppleAuthCPRelay, IOService);

class AppleBatteryAuth : public IOService {
	OSDeclareDefaultStructors(AppleBatteryAuth);
};
OSDefineMetaClassAndStructors(AppleBatteryAuth, IOService);

class AppleChargerData : public IOService {
	OSDeclareDefaultStructors(AppleChargerData);
};
OSDefineMetaClassAndStructors(AppleChargerData, IOService);

class AppleSmartBatteryManager : public IOService {
	OSDeclareDefaultStructors(AppleSmartBatteryManager);
};
OSDefineMetaClassAndStructors(AppleSmartBatteryManager, IOService);


static AppleSmartBattery * battery;
static AppleSmartBatteryManager * manager;
static AppleSmartBatteryPack * packs[2];
static AppleSmartBatteryBank * banks[2];
static AppleSmartBatteryCell * cells[2];
static AppleAuthCPRelay * relays[2];
static AppleBatteryAuth * auths[2];
static AppleChargerData * charger;

/* As in ZetaBattery.h. */
struct zeta_battery_pack {
	uint32_t size;
	int32_t values[10];
	uint32_t good;
	uint32_t block_size;
	uint8_t block[280];
};
enum { kCurrent, kVoltage, kRemaining, kFull, kPercent, kTemperature, kStatus, kDesign, kPresent, kCycles };
static struct zeta_battery_pack latest[2];
/* Each pack's serial number (make-zeta-adt.py), and when the packs were first used, in seconds since 2001: kept in the phone's flash. */
static char serials[2][20];
static int64_t first_use;
extern "C" bool zeta_flash_note(unsigned which, int64_t * value, bool write);
/*
 * What Apple's gauges measure as WeightedRa, the resistance of the pack in thousandths of an ohm: by how much its voltage gives way when
 * the current changes, from one reading to the next, over all changes large enough to tell. Such changes come when the phone runs on its
 * battery. Until then it is what was last measured (kept in the phone's flash), and before that, as in a new gauge chip, what a cell of
 * this size has: 311 thousandths of an ohm for one ampere-hour, by the iPhone Duo's own two packs (/System/Library/PPM/BatteryModels/V68).
 */
static struct { int32_t mv, ma; bool have; unsigned count; int64_t product, square; } ohms[2];
extern "C" void ZetaBatteryPackReport(unsigned index, const void * pack, unsigned size);

static unsigned u8(const struct zeta_battery_pack & p, unsigned at) { return p.block[at]; }
static unsigned u16(const struct zeta_battery_pack & p, unsigned at) { return p.block[at] | p.block[at + 1] << 8; }
static uint32_t u32(const struct zeta_battery_pack & p, unsigned at) { return u16(p, at) | (uint32_t)u16(p, at + 2) << 16; }

/* The part of the block that comes from the gauge itself is all zeros until the DSP has read it: its design capacity tells. */
static bool gauge(const struct zeta_battery_pack & p) { return p.block_size >= 266 && u16(p, 177) != 0; }


void
AppleSmartBattery::number(const char * key, long long value)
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
AppleSmartBattery::flag(const char * key, bool value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
	}
	OSSafeReleaseNULL(symbol);
}

void
AppleSmartBattery::object(const char * key, OSObject * value)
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

static void
set_u32(OSDictionary * dict, const char * key, uint32_t value)
{
	OSNumber * n = OSNumber::withNumber((unsigned long long) value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

static void
set_data(OSDictionary * dict, const char * key, const void * bytes, unsigned len)
{
	OSData * d = OSData::withBytes(bytes, len);

	if (d != NULL) {
		dict->setObject(key, d);
		d->release();
	}
}

static uint32_t
resistance(unsigned i)
{
	const auto & o = ohms[i];

	const int64_t measured = o.count >= 6 && o.square > 0 && o.product < 0 ? -o.product * 1000 / o.square : 0;
	const int32_t design = latest[i].good & 1u << kDesign ? (int16_t)latest[i].values[kDesign] : 0;
	static bool asked[2];
	static int64_t kept[2];

	if (!asked[i]) {
		asked[i] = true;
		(void)zeta_flash_note(2 + i, &kept[i], false);
	}
	if (measured > 0 && measured < 5000) {
		const int64_t apart = measured > kept[i] ? measured - kept[i] : kept[i] - measured;

		if (apart * 10 > measured) {    /* written only when it has changed by a tenth */
			kept[i] = measured;
			(void)zeta_flash_note(2 + i, &kept[i], true);
		}
		return (uint32_t)measured;
	}
	return kept[i] > 0 ? (uint32_t)kept[i] : design > 0 ? 311000u / (uint32_t)design : 0;
}

static void
measure(unsigned i)
{
	const struct zeta_battery_pack & p = latest[i];
	auto & o = ohms[i];

	if ((p.good & 3) != 3) {
		return;
	}
	const int32_t ma = (int16_t)p.values[kCurrent], mv = (int16_t)p.values[kVoltage], di = ma - o.ma, dv = mv - o.mv;

	/* (positive: out of the pack) */
	if (o.have && (di >= 80 || di <= -80)) {
		o.product += (int64_t)di * dv;
		o.square += (int64_t)di * di;
		o.count++;
	}
	o.ma = ma;
	o.mv = mv;
	o.have = true;
}

static uint32_t
seconds_now(void)
{
	clock_sec_t s;
	clock_usec_t us;

	clock_get_calendar_microtime(&s, &us);
	return (uint32_t)s;
}

/* iOS sets the day when an iPhone is activated. Where nobody has, it is the day on which iOS first had these packs. */
static void
first_use_day(void)
{
	static bool asked;
	const uint32_t now = seconds_now();

	if (!asked) {
		asked = true;
		(void)zeta_flash_note(1, &first_use, false);
	}
	if (first_use == 0 && now > 1767225600) {
		first_use = (int64_t)now - 978307200;
		(void)zeta_flash_note(1, &first_use, true);
	}
}

IOReturn
AppleSmartBattery::setProperties(OSObject * wanted)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, wanted);
	OSNumber * day = dict != NULL ? OSDynamicCast(OSNumber, dict->getObject("DateOfFirstUse")) : NULL;

	if (day == NULL) {
		return IOPMPowerSource::setProperties(wanted);
	}
	if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		return kIOReturnNotPrivileged;
	}
	first_use = (int64_t)day->unsigned64BitValue();
	return zeta_flash_note(1, &first_use, true) ? kIOReturnSuccess : kIOReturnIOError;
}

/* The same for both packs: what a pack's gauge has kept over its life. */
static void
lifetime_of(OSDictionary * data, const struct zeta_battery_pack & p)
{
	OSDictionary * life = OSDictionary::withCapacity(12);

	if (life == NULL) {
		return;
	}
	if (gauge(p)) {
		set_u32(life, "MaximumPackVoltage", u16(p, 202));
		set_u32(life, "MinimumPackVoltage", u16(p, 204));
		set_u32(life, "MaximumChargeCurrent", (uint32_t)(int16_t)u16(p, 206));
		set_u32(life, "MaximumDischargeCurrent", (uint32_t)(int16_t)u16(p, 208));
		set_u32(life, "MaximumTemperature", (uint32_t)(int8_t)u8(p, 212));
		set_u32(life, "MinimumTemperature", (uint32_t)(int8_t)u8(p, 213));
		set_u32(life, "TotalOperatingTime", u32(p, 214));
		set_u32(life, "QmaxUpdSuccessCount", u16(p, 222));
		set_u32(life, "CycleCountLastQmax", u16(p, 224));
	} else {
		set_u32(life, "TotalOperatingTime", 0);
	}
	/* batteryintelligenced's OnDeviceACAM wants time bins of 4 bytes here; this phone's gauges keep none that match Apple's */
	const uint32_t none = 0;
	set_data(life, "TimeAtHighSoc", &none, sizeof(none));
	data->setObject("LifetimeData", life);
	life->release();
}

static void
set_text(OSDictionary * dict, const char * key, const char * text)
{
	OSString * t = OSString::withCString(text);

	if (t != NULL) {
		dict->setObject(key, t);
		t->release();
	}
}

/* Each pack's, bank's and cell's own values. */
static void
pack_values(unsigned i)
{
	const struct zeta_battery_pack & p = latest[i];
	OSDictionary * data = OSDictionary::withCapacity(24), * bank = OSDictionary::withCapacity(16);

	if (data != NULL && bank != NULL) {
#define VALUE(dict, key, k) do {if (p.good & 1u << (k)) set_u32(dict, key, (uint32_t)(int16_t)p.values[k]);} while (0)
		VALUE(data, "RemainingCapacity", kRemaining);
		VALUE(data, "AppleRawCurrentCapacity", kRemaining);
		VALUE(data, "MaxCapacity", kFull);
		VALUE(data, "AppleRawMaxCapacity", kFull);
		VALUE(data, "NominalChargeCapacity", kFull);
		VALUE(data, "DesignCapacity", kDesign);
		VALUE(data, "Voltage", kVoltage);
		if (p.good & 1u << kCurrent) {          /* the DSP counts what leaves the pack, Darwin what goes into it */
			set_u32(data, "AverageCurrent", (uint32_t)-(int16_t)p.values[kCurrent]);
		}
		if (serials[i][0] != 0) {
			set_text(data, "Serial", serials[i]);
		}
		if (first_use > 0) {
			set_u32(data, "DateOfFirstUse", (uint32_t)first_use);
		}
		if (resistance(i) > 0) {
			set_u32(data, "WeightedRa", resistance(i));
			set_u32(bank, "WeightedRa", resistance(i));
		}
		/*
		 * The cells by the numbers of the iPhone Duo's: its small pack (2 Ah) and its large one (3 Ah). thermalmonitord takes from its
		 * settings for this model what each may have for resistance before it is worn, peakpowermanagerd its file of the cell's curves.
		 */
		set_u32(data, "AlgoChemID", i == 0 ? 1019501010 : 1019511010);
		set_u32(data, "ChemID", i == 0 ? 1019501010 : 1019511010);
		set_u32(bank, "AlgoChemID", i == 0 ? 1019501010 : 1019511010);
		set_u32(bank, "ChemID", i == 0 ? 1019501010 : 1019511010);
		if (p.good & 1u << kStatus) {
			data->setObject("FullyCharged", p.values[kStatus] == 4 ? kOSBooleanTrue : kOSBooleanFalse);
		}
		VALUE(data, "CycleCount", kCycles);
		VALUE(data, "StateOfCharge", kPercent);
		VALUE(bank, "CellVoltage", kVoltage);
		VALUE(bank, "StateOfCharge", kPercent);
		VALUE(bank, "CurrentCapacity", kRemaining);
		VALUE(bank, "MaxCapacity", kFull);
#undef VALUE
		if (p.good & 1u << kTemperature) {      /* tenths of a degree; Darwin's are hundredths */
			set_u32(data, "Temperature", (uint32_t)((int16_t)p.values[kTemperature] * 10));
		}
		if (p.block_size >= 266) {
			set_u32(data, "BatteryCellDisconnectCount", u8(p, 82));
		}
		if (gauge(p)) {
			static const struct { const char * key; unsigned at; } ra[] = {
				{ "Ra00", 244 }, { "Ra03", 246 }, { "Ra06", 248 }, { "Ra09", 250 }, { "Ra14", 252 } };
			set_u32(data, "Qmax", u16(p, 230));
			set_u32(data, "DailyMinSoc", u8(p, 164));
			set_u32(bank, "Qmax", u16(p, 230));
			for (const auto & r : ra) {
				set_u32(bank, r.key, u16(p, r.at));
			}
		}
		lifetime_of(data, p);
		packs[i]->setProperty("BatteryData", data);
		banks[i]->setProperty("BatteryData", bank);
	}
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(bank);
}

void
ZetaBatteryPackReport(unsigned index, const void * pack, unsigned size)
{
	if (index < 2 && size == sizeof(latest[0]) && packs[index] != NULL && banks[index] != NULL) {
		latest[index] = *(const struct zeta_battery_pack *)pack;
		measure(index);
		first_use_day();
		pack_values(index);
	}
}

/* BatteryData and ChargerData of the whole battery: batteryintelligenced wants both and LifetimeData before it starts. */
void
AppleSmartBattery::dicts(int32_t cycles)
{
	OSDictionary * battData = OSDictionary::withCapacity(16);
	OSDictionary * chargerData = OSDictionary::withCapacity(8);

	if (battData != NULL && chargerData != NULL) {
		const struct zeta_battery_pack & a = latest[0], & b = latest[1];
		const uint32_t both = a.good & b.good;
		const struct { const char * key; int value; } sums[] = {
			{ "RemainingCapacity", kRemaining }, { "MaxCapacity", kFull }, { "NominalChargeCapacity", kFull }, { "DesignCapacity", kDesign } };

		if (cycles > 0) {
			set_u32(battData, "CycleCount", (uint32_t)cycles);
		}
		if (serials[0][0] != 0) {
			set_text(battData, "Serial", serials[0]);
		}
		if (first_use > 0) {
			set_u32(battData, "DateOfFirstUse", (uint32_t)first_use);
		}
		for (const auto & e : sums) {
			if (both & 1u << e.value) {
				set_u32(battData, e.key, (uint32_t)((int16_t)a.values[e.value] + (int16_t)b.values[e.value]));
			}
		}
		lifetime_of(battData, a);
		if (a.block_size >= 266) {
			set_u32(chargerData, "ChargingCurrent", u32(a, 104));
			set_u32(chargerData, "ChargingVoltage", u32(a, 108));
		}
		set_u32(chargerData, "NotChargingReason", 0);
		/* the gauge's own charging voltage; batteryintelligenced takes 4335 to 4505 mV */
		const unsigned limit = gauge(a) ? u16(a, 179) : 0;
		set_u32(chargerData, "VacVoltageLimit", limit >= 4335 && limit <= 4505 ? limit : 4400u);
		object("BatteryData", battData);
		object("ChargerData", chargerData);
		if (charger != NULL) {
			charger->setProperty("ChargerData", chargerData);
		}
	}
	OSSafeReleaseNULL(battData);
	OSSafeReleaseNULL(chargerData);
}

/* The empty BatteryData/ChargerData skeletons for the service made at boot, before the first reading. */
void
AppleSmartBattery::placeholders(void)
{
	dicts(0);
}

void
AppleSmartBattery::report(const struct zeta_battery_state * b)
{
	int percent = (b->percent_hundredths + 50) / 100;
	int amperage = b->current_ua / 1000;

	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	setBatteryInstalled(b->present != 0);
	setExternalConnected(b->external != 0);
	setExternalChargeCapable(b->external != 0);
	setIsCharging(b->status == 1);                          /* POWER_SUPPLY_STATUS_CHARGING */
	flag("FullyCharged", b->status == 4);                   /* POWER_SUPPLY_STATUS_FULL */
	flag("AppleRawExternalConnected", b->external != 0);
	setCurrentCapacity((unsigned) percent);
	setMaxCapacity(100);
	setVoltage((unsigned) (b->voltage_uv > 0 ? b->voltage_uv / 1000 : 0));
	setAmperage(amperage);
	number("InstantAmperage", amperage);
	number("Temperature", b->temperature_hundredths);
	setTimeRemaining(-1);
	number("AvgTimeToEmpty", 65535);
	number("AvgTimeToFull", 65535);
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
	/* the DSP gives no cycles for both packs together: those of the pack that has more */
	int cycles = b->cycles;
	for (const auto & p : latest) {
		if ((p.good & 1u << kCycles) && (int16_t)p.values[kCycles] > cycles) {
			cycles = (int16_t)p.values[kCycles];
		}
	}
	if (cycles > 0) {
		setCycleCount((unsigned) cycles);
	}
	dicts(cycles);

	if (b->external) {
		OSDictionary * adapter = OSDictionary::withCapacity(6);
		long long mv = b->usb_voltage_uv / 1000, ma = b->usb_current_ua / 1000;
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
	updateStatus();
}

/* One service under another; it is announced once all are there. (Each class's own init(): IOPMPowerSource's is not IOService's.) */
template <class Service> static bool
put(Service * made, const char * name, IOService * under)
{
	if (made == NULL || under == NULL || !made->init()) {
		return false;
	}
	made->setName(name);
	return made->attach(under) && made->start(under);
}

static void
number_of(IOService * service, const char * key, unsigned value)
{
	service->setProperty(key, value, 32);
}

static AppleSmartBattery *
make_service(void)
{
	AppleSmartBattery * made = OSTypeAlloc(AppleSmartBattery);

	manager = OSTypeAlloc(AppleSmartBatteryManager);
	if (made == NULL || !put(manager, "AppleSmartBatteryManager", IOService::getPlatform()) || !put(made, "AppleSmartBattery", manager)) {
		return NULL;
	}
	made->setProperty("built-in", kOSBooleanTrue);
	number_of(made, "BatteryPackCount", 2);
	number_of(made, "ChargerCount", 1);
	for (unsigned i = 0; i < 2; i++) {
		packs[i] = OSTypeAlloc(AppleSmartBatteryPack);
		banks[i] = OSTypeAlloc(AppleSmartBatteryBank);
		cells[i] = OSTypeAlloc(AppleSmartBatteryCell);
		if (!put(packs[i], "AppleSmartBatteryPack", made) || !put(banks[i], "AppleSmartBatteryBank", packs[i]) ||
		    !put(cells[i], "AppleSmartBatteryCell", banks[i])) {
			return NULL;
		}
		relays[i] = OSTypeAlloc(AppleAuthCPRelay);
		auths[i] = OSTypeAlloc(AppleBatteryAuth);
		if (!put(auths[i], "AppleBatteryAuth", packs[i]) || !put(relays[i], "AppleAuthCPRelay", auths[i])) {
			return NULL;
		}
		relays[i]->setProperty("isTrusted", kOSBooleanTrue);
		relays[i]->setProperty("isTrustedForUI", kOSBooleanTrue);
		relays[i]->setProperty("InternalComponent", kOSBooleanTrue);
		number_of(auths[i], "PackIndex", i);
		number_of(auths[i], "CommunicationError", 0);
		number_of(auths[i], "CoProcError", 0);
		auths[i]->setProperty("BatteryAuthPassed", kOSBooleanTrue);
		auths[i]->setProperty("TrustedBatteryEnabled", kOSBooleanFalse);        /* (no signed copy of the values in a chip) */
		number_of(packs[i], "ID", i);
		number_of(packs[i], "BankCount", 1);
		number_of(banks[i], "BankID", 0);
		number_of(banks[i], "PackID", i);
		number_of(cells[i], "CellID", 0);
		number_of(cells[i], "BankID", 0);
		number_of(cells[i], "PackID", i);
		pack_values(i);
	}
	charger = OSTypeAlloc(AppleChargerData);
	if (!put(charger, "AppleChargerData", made)) {
		return NULL;
	}
	number_of(charger, "ID", 0);
	made->placeholders();
	manager->registerService();
	for (unsigned i = 0; i < 2; i++) {
		cells[i]->registerService();
		banks[i]->registerService();
		packs[i]->registerService();
		relays[i]->registerService();
		auths[i]->registerService();
	}
	charger->registerService();
	made->registerService();
	return made;
}

/* At boot (zeta_battery_init), so the power source exists before daemons ask for it; readings fill in later. */
bool
ZetaBatteryStart(void)
{
	if (battery == NULL) {
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * both = chosen != NULL ? OSDynamicCast(OSData, chosen->getProperty("zeta-battery-serials")) : NULL;

		if (both != NULL && both->getLength() == 38) {
			memcpy(serials[0], both->getBytesNoCopy(0, 19), 18);
			memcpy(serials[1], both->getBytesNoCopy(19, 19), 18);
		}
		OSSafeReleaseNULL(chosen);
		battery = make_service();
	}
	return battery != NULL;
}

/* With every reading of the battery (bsd/dev/star/zeta_battery.c). One caller at a time. */
void
ZetaBatteryReport(const void * state, unsigned size)
{
	const struct zeta_battery_state * b = (const struct zeta_battery_state *) state;

	if (size != sizeof(struct zeta_battery_state) || b->size != sizeof(struct zeta_battery_state)) {
		static bool said;

		if (!said) {
			said = true;
			IOLog("ZetaBattery: the battery's state is %u bytes, not %lu: bsd/sys/zeta_battery.h and this file disagree\n",
			    size, sizeof(struct zeta_battery_state));
		}
		return;
	}
	if (battery == NULL && !ZetaBatteryStart()) {
		return;
	}
	battery->report(b);
	static bool announced;
	if (!announced) {
		announced = true;
		IOLog("ZetaBattery: the battery's power source is up: %d%%, %s\n", (b->percent_hundredths + 50) / 100,
		    b->external ? (b->status == 1 ? "charging" : "on a charger, not charging") : "not on a charger");
	}
	/* each change of charger or charging state, to tell a charger that drops out from one that stops charging */
	static int32_t external = -1, status = -1, usb_type = -1;
	if (b->external != external || b->status != status || b->usb_type != usb_type) {
		external = b->external;
		status = b->status;
		usb_type = b->usb_type;
		IOLog("ZetaBattery: %d%%, %s, status %d, %d mA; USB type %d, %d mV, %d mA\n", (b->percent_hundredths + 50) / 100,
		    b->external ? "on a charger" : "not on a charger", b->status, -(b->current_ua / 1000), b->usb_type,
		    b->usb_voltage_uv / 1000, b->usb_current_ua / 1000);
	}
}
