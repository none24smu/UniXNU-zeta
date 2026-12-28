/*
 * AppleSMC: the power and sensor controller that an iPhone Duo has and this phone does not, with this phone's own values.
 *
 * iOS 27 opens the service "AppleSMC" through libSMC.dylib. PerfPowerServices asks for the names of all values one after the other
 * until it is told that there are no more, and never ends where the service is missing; thermalmonitord writes the temperatures of
 * the case to it (V68AP-Info.plist: usesSMCSensorExchange, groups zETM and zECm); batteryintelligenced and PerfPowerServices read
 * the battery's values. What a call looks like was read from the libSMC.dylib of 24A94425: call 2 with 168 bytes each way,
 *   0 the value's name, 0x1c its size, 0x20 its type, 0x24 what may be done with it, 0x28 the result, 0x2a the request, 0x2c a
 *   number, 0x30 up to 120 bytes of the value.
 *
 * Only what the phone measures is offered. A name that is not here is answered as the chip itself does: not found.
 */
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

/* the same as in ZetaBattery.h, which is not seen from here */
struct zeta_battery_state {
	uint32_t size;
	int32_t percent_hundredths, voltage_uv, current_ua, temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type, usb_voltage_uv, usb_current_ua;
};
extern "C" bool zeta_battery_last(struct zeta_battery_state *b);        /* false before the first reading */
extern "C" bool ZetaSmcStart(void);

namespace {
enum { kOpen = 0, kClose = 1, kHandle = 2 };                                            /* calls */
enum { kRead = 5, kWrite = 6, kNameOf = 8, kDescribe = 9 };                             /* requests in call 2 */
enum { kGood = 0, kBadCommand = 0x82, kNotFound = 0x84, kNotWritable = 0x86, kSizeMismatch = 0x87, kNoMore = 0xb8 };
enum { kReadable = 0x80, kWritable = 0x40 };

struct Message {
	uint32_t name;
	uint8_t version_and_limits[0x18];
	uint32_t size, type;
	uint8_t may, pad[3];
	uint8_t result, status, request, pad2;
	uint32_t number;
	uint8_t bytes[120];
};
static_assert(sizeof(Message) == 168 && offsetof(Message, bytes) == 0x30 && offsetof(Message, request) == 0x2a, "libSMC's layout");

constexpr uint32_t
word(const char (&s)[5])
{
	return (uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8 | (uint32_t)s[3];
}

enum Source { kCount, kPercent, kVoltage, kCurrent, kPower, kCycles, kFull, kDesign, kRemaining, kKelvin, kCelsius, kExternal, kCase, kInside };
struct Value {
	uint32_t name, type;
	uint8_t size, may, source;
};
/* in the order of their names, as the chip lists them */
const Value values[] = {
	{ word("#KEY"), word("ui32"), 4, kReadable, kCount },
	{ word("B0AC"), word("si16"), 2, kReadable, kCurrent },         /* mA, positive while the battery takes charge */
	{ word("B0AP"), word("si32"), 4, kReadable, kPower },           /* mW */
	{ word("B0AT"), word("ui16"), 2, kReadable, kKelvin },          /* tenths of a kelvin */
	{ word("B0AV"), word("ui16"), 2, kReadable, kVoltage },         /* mV */
	{ word("B0CT"), word("ui16"), 2, kReadable, kCycles },
	{ word("B0DC"), word("ui16"), 2, kReadable, kDesign },          /* mAh */
	{ word("B0FC"), word("ui16"), 2, kReadable, kFull },            /* mAh */
	{ word("B0RM"), word("ui16"), 2, kReadable, kRemaining },       /* mAh, high byte first */
	{ word("BUIC"), word("ui8 "), 1, kReadable, kPercent },
	{ word("CHCE"), word("ui8 "), 1, kReadable, kExternal },
	{ word("TB0T"), word("flt "), 4, kReadable, kCelsius },
	{ word("zECm"), word("hex_"), 120, kReadable | kWritable, kCase },
	{ word("zETM"), word("hex_"), 120, kReadable | kWritable, kInside },
};
enum { kValues = sizeof(values) / sizeof(values[0]) };
uint8_t exchanged[2][120];
IOLock *guard;

uint32_t
celsius(int32_t hundredths)
{
	/* the float of hundredths / 100, without the kernel's floating point */
	uint32_t sign = 0;
	uint64_t n = (uint64_t)(int64_t)hundredths;

	if (hundredths < 0) {
		sign = 0x80000000u;
		n = (uint64_t)-(int64_t)hundredths;
	}
	if (n == 0) {
		return 0;
	}
	int exponent = 0;
	n = (n << 32) / 100;                                            /* 32 bits behind the point */
	while (n >= 1ull << 33) {
		n >>= 1;
		exponent++;
	}
	while (n < 1ull << 32) {
		n <<= 1;
		exponent--;
	}
	return sign | (uint32_t)(exponent + 127) << 23 | (uint32_t)((n - (1ull << 32)) >> 9);
}

bool
look(const Value &v, uint8_t *to)
{
	struct zeta_battery_state b;
	int64_t n = 0;

	if (v.source == kCase || v.source == kInside) {
		bcopy(exchanged[v.source == kInside], to, v.size);
		return true;
	}
	if (v.source == kCount) {
		to[0] = to[1] = to[2] = 0;
		to[3] = kValues;
		return true;
	}
	if (!zeta_battery_last(&b)) {
		return false;
	}
	switch (v.source) {
	case kPercent: n = (b.percent_hundredths + 50) / 100; break;
	case kVoltage: n = b.voltage_uv / 1000; break;
	case kCurrent: n = b.current_ua / 1000; break;
	case kPower: n = (int64_t)b.voltage_uv * b.current_ua / 1000000000; break;
	case kCycles: n = b.cycles; break;
	case kFull: n = b.full_uah / 1000; break;
	case kDesign: n = b.design_uah / 1000; break;
	case kRemaining: n = b.charge_uah / 1000; n = (n & 0xff) << 8 | (n >> 8 & 0xff); break;
	case kKelvin: n = (b.temperature_hundredths + 27315) / 10; break;
	case kCelsius: n = celsius(b.temperature_hundredths); break;
	case kExternal: n = b.external != 0; break;
	}
	bcopy(&n, to, v.size);
	return true;
}

void
answer(const Message &in, Message &out)
{
	out.result = kNotFound;
	if (in.request == kNameOf) {
		out.result = in.number < kValues ? kGood : kNoMore;
		out.name = in.number < kValues ? values[in.number].name : 0;
		return;
	}
	if (in.request != kRead && in.request != kWrite && in.request != kDescribe) {
		out.result = kBadCommand;
		return;
	}
	for (const Value &v : values) {
		if (v.name != in.name) {
			continue;
		}
		out.name = v.name;
		if (in.request == kDescribe) {
			out.size = v.size;
			out.type = v.type;
			out.may = v.may;
			out.result = kGood;
		} else if (in.size != v.size) {
			out.result = kSizeMismatch;
		} else if (in.request == kRead) {
			out.size = v.size;
			out.result = look(v, out.bytes) ? kGood : kNotFound;
		} else if (!(v.may & kWritable)) {
			out.result = kNotWritable;
		} else {
			bcopy(in.bytes, exchanged[v.source == kInside], v.size);
			out.result = kGood;
		}
		return;
	}
}
}

class AppleSMCClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleSMCClient)
public:
	bool initWithTask(task_t owner, void *security, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient)

bool
AppleSMCClient::initWithTask(task_t owner, void *security, UInt32 type, OSDictionary *properties)
{
	OSObject *right = IOUserClient::copyClientEntitlement(owner, "com.apple.private.applesmc.user-access");
	const bool allowed = right == kOSBooleanTrue || clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;

	OSSafeReleaseNULL(right);
	return allowed && IOUserClient::initWithTask(owner, security, type, properties);
}

bool
AppleSMCClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
	return true;
}

IOReturn
AppleSMCClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn
AppleSMCClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *)
{
	if (selector == kOpen || selector == kClose) {
		return kIOReturnSuccess;
	}
	if (selector != kHandle) {
		return kIOReturnUnsupported;
	}
	if (a->structureInputSize != sizeof(Message) || a->structureOutputSize != sizeof(Message) || !a->structureInput || !a->structureOutput) {
		return kIOReturnBadArgument;
	}
	Message in, out;
	bcopy(a->structureInput, &in, sizeof(in));
	bzero(&out, sizeof(out));
	IOLockLock(guard);
	answer(in, out);
	IOLockUnlock(guard);
	bcopy(&out, a->structureOutput, sizeof(out));
	return kIOReturnSuccess;
}

class AppleSMC : public IOService {
	OSDeclareDefaultStructors(AppleSMC)
public:
	IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleSMC, IOService)

IOReturn
AppleSMC::newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
	AppleSMCClient *client = OSTypeAlloc(AppleSMCClient);

	if (!client) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owner, security, type, properties)) {
		client->release();
		return kIOReturnNotPermitted;
	}
	if (!client->attach(this)) {
		client->release();
		return kIOReturnError;
	}
	if (!client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

bool
ZetaSmcStart(void)
{
	IOService *root = IOService::getPlatform();
	AppleSMC *smc = OSTypeAlloc(AppleSMC);

	guard = IOLockAlloc();
	if (!root || !smc || !guard || !smc->init()) {
		OSSafeReleaseNULL(smc);
		return false;
	}
	smc->setName("AppleSMC");
	if (!smc->attach(root)) {
		smc->release();
		return false;
	}
	if (!smc->start(root)) {
		smc->detach(root);
		smc->release();
		return false;
	}
	smc->registerService();
	IOLog("AppleSMC: %u values\n", (unsigned)kValues);
	return true;
}
