/*
 * AppleDialogSPMIPMU: the main power chip of an iPhone Duo, as programs see it.
 *
 * That chip keeps a few small numbers while the phone is off, and its driver offers them as properties. bluetoothd reads and writes
 * whether the radio's low-power firmware may stay on after shutdown (IOPMUBootLPMFWOK, for Find My), nfcd the same for express cards
 * (IOPMUBootLPMFWSCC, IOPMUBootLPMCtrl); both look for the service whose IOPMUPrimary is there. DumpPanic waits for it too. Names and
 * what may be written are from the driver in the kernelcache of 24A94425. This phone's power chips (PMK8350, PM8350) are driven by
 * their own code; the numbers are kept for as long as the phone runs, and nothing of this phone stays on when it is off.
 * IOPMUBootLPMCtrl is a dictionary of seven numbers (which low-power stages are on, which firmware image they start); a write changes
 * the numbers it names. nfcd copies it as a dictionary, so that a plain number there ends nfcd.
 * IOPMUBootErrorClear and the other fault values are only there on an iPhone after a failed start, and so are not here.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>

extern "C" void ZetaPmuStart(void);

class AppleDialogSPMIPMU : public IOService {
	OSDeclareDefaultStructors(AppleDialogSPMIPMU)
public:
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleDialogSPMIPMU, IOService)

static const char *const control[] = { "lpm0", "lpm1", "lpm2", "lpm3", "lpm4", "imgIdx", "imgIdxFindMy" };
#define CONTROLS (sizeof(control) / sizeof(control[0]))

static const char *const kept[] = {
	"IOPMUBootLPMFWOK", "IOPMUBootLPMFWSCC", "IOPMUBootLPMState", "IOPMUBootUPOState", "IOPMUBootSOCDClear",
	"IOPMUSetBootStagePanicSafe", "IOPMUDisableResetIn2",
};

IOReturn
AppleDialogSPMIPMU::setProperties(OSObject *properties)
{
	OSDictionary *given = OSDynamicCast(OSDictionary, properties);
	bool known = false;
	OSDictionary *stages, *old, *now;

	if (!given) {
		return kIOReturnBadArgument;
	}
	for (unsigned i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
		OSObject *value = given->getObject(kept[i]);
		if (OSNumber *number = OSDynamicCast(OSNumber, value)) {
			setProperty(kept[i], number->unsigned32BitValue(), 32);
			known = true;
		} else if (OSBoolean *boolean = OSDynamicCast(OSBoolean, value)) {
			setProperty(kept[i], boolean->isTrue() ? 1 : 0, 32);
			known = true;
		}
	}
	if ((stages = OSDynamicCast(OSDictionary, given->getObject("IOPMUBootLPMCtrl")))) {
		OSObject *held = copyProperty("IOPMUBootLPMCtrl");

		if ((old = OSDynamicCast(OSDictionary, held)) && (now = OSDictionary::withDictionary(old))) {
			for (unsigned i = 0; i < CONTROLS; i++) {
				OSNumber *number = OSDynamicCast(OSNumber, stages->getObject(control[i]));
				OSNumber *copy = number ? OSNumber::withNumber(number->unsigned32BitValue(), 32) : NULL;
				if (copy) {
					now->setObject(control[i], copy);
					copy->release();
				}
			}
			setProperty("IOPMUBootLPMCtrl", now);
			now->release();
			known = true;
		}
		OSSafeReleaseNULL(held);
	}
	return known ? kIOReturnSuccess : kIOReturnUnsupported;    /* a restart through the chip is the platform's business */
}

void
ZetaPmuStart(void)
{
	static AppleDialogSPMIPMU *pmu;
	IOService *platform = IOService::getPlatform();

	if (pmu || !platform || !(pmu = OSTypeAlloc(AppleDialogSPMIPMU)) || !pmu->init()) {
		return;
	}
	pmu->setName("AppleDialogSPMIPMU");
	pmu->setProperty("IOPMUPrimary", kOSBooleanTrue);
	for (unsigned i = 0; i < 5; i++) {
		pmu->setProperty(kept[i], (unsigned long long)0, 32);
	}
	pmu->setProperty("IOPMUBootReasonLPMSU", (unsigned long long)0, 32);
	OSNumber *zero = OSNumber::withNumber((unsigned long long)0, 32);
	OSDictionary *stages = OSDictionary::withCapacity(CONTROLS);
	if (zero && stages) {
		for (unsigned i = 0; i < CONTROLS; i++) {
			stages->setObject(control[i], zero);
		}
		pmu->setProperty("IOPMUBootLPMCtrl", stages);
	}
	OSSafeReleaseNULL(zero);
	OSSafeReleaseNULL(stages);
	if (pmu->attach(platform)) {
		pmu->registerService();
	}
}
