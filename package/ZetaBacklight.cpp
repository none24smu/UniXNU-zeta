// AppleARMBacklight as iOS's CoreBrightness looks for it (findBacklight: a service with backlight-control = true that is an
// AppleARMBacklight). It carries the /backlight node of the device tree, which has the iPhone Duo's own brightness settings
// (make-zeta-adt.py) with this phone's panel limits, and says what the panels can do. The brightness itself arrives at the
// framebuffer as IOMFBBrightnessLevel, nits in 16.16 (NativeLegacyDisplay.cpp dSetProperties).
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSNumber.h>

extern "C" bool ZetaBacklightStart(void);
extern "C" void zeta_panel_brightness(unsigned level);                 // DsiPanel.cpp
extern "C" void zeta_panel_nits(uint32_t fixed);
extern "C" uint32_t zeta_panel_nits_now(void);

namespace {
// The panels take 0..0x7ff over DSI (stock device tree qcom,mdss-dsi-bl-max-level), linear in light. Reviewers measured 672
// and 696 nits at the top of stock's slider; the 800 of the data sheet are a peak.
constexpr uint32_t kMaxLevel = 0x7ff, kMaxNits = 680, kMidNits = 140, kMinNits = 2;
uint32_t gNits = (uint32_t)(400ULL * kMaxNits * 65536 / kMaxLevel);     // the level the panels start at

bool
put(OSDictionary *into, const char *key, uint32_t nits)
{
	OSNumber *number = OSNumber::withNumber((unsigned long long)nits << 16, 32);
	const bool good = number && into->setObject(key, number);
	OSSafeReleaseNULL(number);
	return good;
}
}

extern "C" void
zeta_panel_nits(uint32_t fixed)
{
	const uint64_t top = (uint64_t)kMaxNits << 16;
	const uint64_t nits = fixed < top ? fixed : top;
	unsigned level = (unsigned)((nits * kMaxLevel + top / 2) / top);
	if (nits && !level) {
		level = 1;
	}
	gNits = (uint32_t)nits;
	zeta_panel_brightness(level);
}
extern "C" uint32_t
zeta_panel_nits_now(void)
{
	return gNits;
}

// The object is of Apple's own class, from AppleARMPlatform of the kernel kit: iOS asks for it by name, and a second class of
// that name cannot be. Its start() wants a backlight chip driven by current; an OLED panel has none. So the object is made as
// `new` makes it and given a copy of the class's table with this panel's answers at the few places that touch such a chip.
namespace {
constexpr unsigned kSlots = 273;                                       // of KDK 25F84, then a zero word
enum : unsigned { kSetProperties = 100, kConfigureReport = 137, kUpdateReport = 138, kGetWorkLoop = 215, kCallPlatform = 221,
    kMessage = 236, kSetPowerState = 259 };
uintptr_t gTable[2 + kSlots + 1];

// CoreBrightness writes brightness-nits here and the same value to the framebuffer, which is the one that acts.
IOReturn
lightSetProperties(IOService *self, OSObject *properties)
{
	OSDictionary *wanted = OSDynamicCast(OSDictionary, properties);
	static const char *const keys[] = {"brightness-nits", "brightness-nits-cap"};
	if (!wanted) {
		return kIOReturnBadArgument;
	}
	for (const char *key : keys) {
		if (OSNumber *value = OSDynamicCast(OSNumber, wanted->getObject(key))) {
			self->setProperty(key, value);
		}
	}
	return kIOReturnSuccess;
}
IOReturn
lightReport(IOService *, IOReportChannelList *, uint32_t, void *, void *)
{
	return kIOReturnUnsupported;
}
IOWorkLoop *
lightWorkLoop(const IOService *self)
{
	return self->IOService::getWorkLoop();
}
IOReturn
lightCall(IOService *self, const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d)
{
	return self->IOService::callPlatformFunction(name, wait, a, b, c, d);
}
IOReturn
lightMessage(IOService *self, UInt32 type, IOService *provider, void *argument)
{
	return self->IOService::message(type, provider, argument);
}
IOReturn
lightPower(IOService *, unsigned long, IOService *)
{
	return kIOPMAckImplied;
}

bool
describe(IOService *light)
{
	IORegistryEntry *node = IORegistryEntry::fromPath("/backlight", gIODTPlane);
	OSDictionary *settings = node ? node->dictionaryWithProperties() : nullptr;
	OSDictionary *panel = OSDictionary::withCapacity(6), *brightness = OSDictionary::withCapacity(3),
	    *parameters = OSDictionary::withCapacity(1);
	bool good = settings && panel && brightness && parameters;
	if (good) {
		settings->removeObject("name");
		settings->removeObject("device_type");
		settings->removeObject("AAPL,phandle");
		OSCollectionIterator *keys = OSCollectionIterator::withCollection(settings);
		while (OSSymbol *key = keys ? OSDynamicCast(OSSymbol, keys->getNextObject()) : nullptr) {
			light->setProperty(key, settings->getObject(key));
		}
		OSSafeReleaseNULL(keys);
		good = put(panel, "lMaxProduct", kMaxNits) && put(panel, "lMidProduct", kMidNits) && put(panel, "lMinProduct", kMinNits) &&
		    put(panel, "lMaxPanel", kMaxNits) && put(panel, "lMidPanel", kMidNits) && put(panel, "lMinPanel", kMinNits) &&
		    put(brightness, "min", 0) && put(brightness, "max", kMaxNits) && put(brightness, "value", gNits >> 16) &&
		    parameters->setObject("brightness", brightness) && light->setProperty("IODisplayParameters", parameters) &&
		    light->setProperty("backlight-calibration-parameters", panel) &&
		    light->setProperty("backlight-control", kOSBooleanTrue);
	}
	OSSafeReleaseNULL(parameters);
	OSSafeReleaseNULL(brightness);
	OSSafeReleaseNULL(panel);
	OSSafeReleaseNULL(settings);
	OSSafeReleaseNULL(node);
	return good;
}

IOService *
make(bool &other)
{
	OSObject *object = OSMetaClass::allocClassWithName("AppleARMBacklight");
	IOService *light = OSDynamicCast(IOService, object);
	if (!light) {
		OSSafeReleaseNULL(object);
		return nullptr;
	}
	const uintptr_t *table = *reinterpret_cast<const uintptr_t *const *>(light);
	if (table[kSlots] != 0 || table[kSlots - 1] == 0) {
		IOLog("AppleARMBacklight: the class's table is not %u slots\n", kSlots);
		other = true;
		return nullptr;
	}
	memcpy(gTable, table - 2, sizeof(gTable));
	auto set = [](unsigned slot, auto function) {gTable[2 + slot] = reinterpret_cast<uintptr_t>(function);};
	set(kSetProperties, &lightSetProperties);
	set(kConfigureReport, &lightReport);
	set(kUpdateReport, &lightReport);
	set(kGetWorkLoop, &lightWorkLoop);
	set(kCallPlatform, &lightCall);
	set(kMessage, &lightMessage);
	set(kSetPowerState, &lightPower);
	*reinterpret_cast<const uintptr_t **>(light) = gTable + 2;
	return light;
}

void
bring(void *, wait_result_t)
{
	IOService *root = IOService::getPlatform(), *light = nullptr;
	bool other = false;
	for (unsigned i = 0; i < 600 && !other && !(light = make(other)); ++i) {
		IOSleep(50);                                            // until AppleARMPlatform is loaded
	}
	bool good = root && light && light->init(nullptr);
	if (good) {
		light->setName("backlight");
		good = light->attach(root) && light->IOService::start(root) && describe(light);
	}
	if (good) {
		light->registerService();
	}
	IOLog("AppleARMBacklight: %s\n", good ? "ready, up to 680 nits" : light ? "no /backlight in the device tree" : "no such class");
	thread_terminate(current_thread());
}
}

extern "C" bool
ZetaBacklightStart(void)
{
	thread_t thread = THREAD_NULL;
	if (kernel_thread_start(bring, nullptr, &thread) != KERN_SUCCESS) {
		return false;
	}
	thread_deallocate(thread);
	return true;
}
