/*
 * ZetaBattery: the phone's battery as Darwin looks for it, an IOPMPowerSource.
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
 * The DSP reports the battery current negative while the battery takes charge (the same value
 * Android's /sys/class/power_supply/battery/current_now shows); Darwin's Amperage is positive
 * while charging, so it is negated here.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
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

class ZetaBattery : public IOPMPowerSource
{
	OSDeclareDefaultStructors(ZetaBattery);

public:
	void report(const struct zeta_battery_state * b);
	void placeholders(void);

private:
	void number(const char * key, long long value);
	void flag(const char * key, bool value);
	void object(const char * key, OSObject * value);
	void dicts(int32_t cycles);
};

OSDefineMetaClassAndStructors(ZetaBattery, IOPMPowerSource);

static ZetaBattery * battery;

void
ZetaBattery::number(const char * key, long long value)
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
ZetaBattery::flag(const char * key, bool value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
	}
	OSSafeReleaseNULL(symbol);
}

void
ZetaBattery::object(const char * key, OSObject * value)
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

/*
 * batteryintelligenced pulls BatteryData/ChargerData out of the registry properties
 * (IORegistryEntryCreateCFProperties on the first IOPMPowerSource match): BatteryAlgorithmsInit
 * requires non-empty BatteryData, ChargerData, and BatteryData["LifetimeData"], and OnDeviceACAM
 * expects TimeAtHighSoc as NSData of 4-byte integer bins and VacVoltageLimit in [4335, 4505] mV.
 */
void
ZetaBattery::dicts(int32_t cycles)
{
	OSDictionary * battData = OSDictionary::withCapacity(4);
	OSDictionary * lifetime = OSDictionary::withCapacity(3);
	OSDictionary * chargerData = OSDictionary::withCapacity(2);

	if (battData != NULL && lifetime != NULL && chargerData != NULL) {
		uint32_t cycleCount = cycles > 0 ? (uint32_t) cycles : 0u;
		uint32_t teqZero = 0u;

		if (cycles > 0) {
			set_u32(battData, "CycleCount", cycleCount);
		}
		set_u32(lifetime, "TotalOperatingTime", 0u);
		set_u32(lifetime, "CycleCountLastQmax", cycleCount);
		set_data(lifetime, "TimeAtHighSoc", &teqZero, sizeof(teqZero));
		set_u32(chargerData, "VacVoltageLimit", 4400u);
		battData->setObject("LifetimeData", lifetime);
		object("BatteryData", battData);
		object("ChargerData", chargerData);
	}
	OSSafeReleaseNULL(battData);
	OSSafeReleaseNULL(lifetime);
	OSSafeReleaseNULL(chargerData);
}

/* The empty BatteryData/ChargerData skeletons for the service made at boot, before the first reading. */
void
ZetaBattery::placeholders(void)
{
	dicts(0);
}

void
ZetaBattery::report(const struct zeta_battery_state * b)
{
	int percent = (b->percent_hundredths + 50) / 100;
	int amperage = -(b->current_ua / 1000);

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
	if (b->cycles > 0) {
		setCycleCount((unsigned) b->cycles);
		dicts(b->cycles);
	}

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

static ZetaBattery *
make_service(void)
{
	ZetaBattery * made = OSTypeAlloc(ZetaBattery);
	IOService * platform = IOService::getPlatform();

	if (platform == NULL || made == NULL || !made->init()) {
		OSSafeReleaseNULL(made);
		return NULL;
	}
	made->placeholders();
	if (!made->attach(platform)) {
		made->release();
		return NULL;
	}
	made->setName("ZetaBattery");
	if (!made->start(platform)) {
		made->detach(platform);
		made->release();
		return NULL;
	}
	made->registerService();
	return made;
}

/* At boot (zeta_battery_init), so the power source exists before daemons ask for it; readings fill in later. */
bool
ZetaBatteryStart(void)
{
	if (battery == NULL) {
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
