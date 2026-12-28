/*
 * HakiosWLAN: the registry entries by which iOS finds the Wi-Fi interface.
 *
 * en0 is made with the BSD interface KPI (bsd/dev/hakios_net.c) and has no IOKit object behind
 * it of its own; iOS looks for two, as IO80211Family would have made them:
 *
 *   - wifid's device is whatever service has the property IO80211InterfaceRole =
 *     "Infrastructure", and IO80211.framework binds to an interface through a service whose
 *     IOInterfaceName is the interface's name. The service has no user client, on purpose:
 *     the framework's attempt to open one fails, it says "Falling back to IOCTL path", and
 *     from then on every request is an ioctl on a socket, which bsd/dev/hakios_apple80211.c
 *     answers.
 *   - SystemConfiguration (SCNetworkInterfaceCopyAll) lists the network interfaces it finds as
 *     objects of the class IONetworkInterface, and calls one a Wi-Fi interface when its parent
 *     is of the class IO80211Controller; type, unit, name and built-in-ness are properties of
 *     the interface, the hardware address one of the controller. configd makes a network
 *     service (DHCP and the rest) for an interface it has listed, and only an interface with a
 *     service can be the one the system routes through -- which wifid waits for after a join
 *     ("failed to become routable interface") before Settings ticks the network.
 *
 * So: a controller of the class IO80211Controller under the platform, and below it one object
 * that is both, an IONetworkInterface with wifid's properties. Both classes are ours, named as
 * IO80211Family and IONetworkingFamily name theirs; neither has anything but properties.
 */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>

extern "C" void HakiosWLANStart(const char * interface, const uint8_t * address);
extern "C" void lx_os_awdl_action(const unsigned char *, unsigned, unsigned, int, unsigned long long);
extern "C" void lx_os_awdl_sync(unsigned);
extern "C" bool HakiosAWDLRequested(void);
extern "C" unsigned HakiosAWDLRole(void);
extern "C" void HakiosNANEvent(uint32_t code, const void *data, unsigned length);

class IO80211Controller : public IOService
{
	OSDeclareDefaultStructors(IO80211Controller);
};

OSDefineMetaClassAndStructors(IO80211Controller, IOService);

class IONetworkInterface : public IOService
{
	OSDeclareDefaultStructors(IONetworkInterface);
};

OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class HakiosWLAN : public IONetworkInterface
{
	OSDeclareDefaultStructors(HakiosWLAN);

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosWLAN, IONetworkInterface);

class IO80211P2PInterface : public IONetworkInterface
{
	OSDeclareDefaultStructors(IO80211P2PInterface);
};

OSDefineMetaClassAndStructors(IO80211P2PInterface, IONetworkInterface);

/* IO80211.framework uses socket requests but requires an IOUserClient
 * event pipe for P2P. The record layout follows UniXNU-sheng's
 * WifiAwdlIoucRing.h and WifiAwdlCore.h (BSD-2-Clause-Patent). */
struct AwdlEvent {
	uint32_t marker;
	uint16_t flags, sequence;
	uint64_t seconds, microseconds;
	uint16_t length, padding;
	uint32_t code;
	char name[16];
};

struct AwdlAction {
	uint8_t source[6], bssid[6];
	uint32_t version, channel, channelFlags;
	uint32_t flags, dwell, lifetime, token, rate;
	int32_t rssi;
	uint32_t macTime, reserved;
	uint64_t tsf;
	int32_t hasChain, chain;
};
static_assert(sizeof(AwdlEvent) == 48 && sizeof(AwdlAction) == 72, "IO80211 P2P event ABI");

class IO80211APIUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IO80211APIUserClient);
	enum { capacity = 65536 };
	IOBufferMemoryDescriptor *ring;
	IOBufferMemoryDescriptor *state;
	OSAsyncReference64 notify;
	uint32_t writeOffset;
	uint16_t sequence;
	bool listening;
	char interface[16];                     /* whose events: the service's that was opened */
	IO80211APIUserClient *next;
	void halt();
	IOReturn initialize();
	void send(uint32_t, const void *, unsigned, const uint8_t *, unsigned);
public:
	virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *,
	    OSObject *, void *) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	virtual void free() APPLE_KEXT_OVERRIDE;
	friend void lx_os_awdl_action(const unsigned char *, unsigned, unsigned, int, unsigned long long);
	friend void lx_os_awdl_sync(unsigned);
	friend void HakiosNANEvent(uint32_t, const void *, unsigned);
};

OSDefineMetaClassAndStructors(IO80211APIUserClient, IOUserClient);
static IOLock *eventLock;
static IO80211APIUserClient *listeners;

bool
IO80211APIUserClient::initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties)
{
	if (type || !IOUserClient::initWithTask(task, security, type, properties)) {
		return false;
	}
	return setProperty(kIOUserClientEntitlementsKey, "com.apple.wifi_awdl.event_monitor") &&
	       setProperty(kIOUserClientDefaultLockingSetPropertiesKey, true) &&
	       setProperty(kIOUserClientDefaultLockingKey, true) &&
	       setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, true);
}

bool
IO80211APIUserClient::start(IOService *provider)
{
	OSObject *property = provider->copyProperty("IOInterfaceName");
	OSString *name = OSDynamicCast(OSString, property);

	strlcpy(interface, name ? name->getCStringNoCopy() : "awdl0", sizeof(interface));
	OSSafeReleaseNULL(property);
	return IOUserClient::start(provider);
}

IOReturn
IO80211APIUserClient::initialize()
{
	if (listening) {
		return kIOReturnBusy;
	}
	const IOOptionBits options = (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryKernelUserShared;
	if (!ring) {
		ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, capacity, page_size);
	}
	if (!state) {
		state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, page_size, page_size);
	}
	if (!ring || !state) {
		return kIOReturnNoMemory;
	}
	bzero(ring->getBytesNoCopy(), capacity);
	bzero(state->getBytesNoCopy(), page_size);
	writeOffset = sequence = 0;
	return kIOReturnSuccess;
}

void
IO80211APIUserClient::halt()
{
	IOLockLock(eventLock);
	if (listening) {
		IO80211APIUserClient **p = &listeners;
		while (*p && *p != this) {
			p = &(*p)->next;
		}
		if (*p) {
			*p = next;
		}
		listening = false;
		next = nullptr;
		releaseAsyncReference64(notify);
		bzero(notify, sizeof(notify));
	}
	IOLockUnlock(eventLock);
}

IOReturn
IO80211APIUserClient::clientClose()
{
	halt();
	terminate();
	return kIOReturnSuccess;
}

void
IO80211APIUserClient::free()
{
	halt();
	OSSafeReleaseNULL(state);
	OSSafeReleaseNULL(ring);
	IOUserClient::free();
}

IOReturn
IO80211APIUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	if (!ring || !state || (type != 1 && type != 2)) {
		return kIOReturnBadArgument;
	}
	*options = type == 1 ? kIOMapReadOnly : 0;
	*memory = type == 1 ? ring : state;
	(*memory)->retain();
	return kIOReturnSuccess;
}

IOReturn
IO80211APIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
    OSObject *, void *)
{
	switch (selector) {
	case 0: {
		/* Apple80211BindToInterfaceWithService probes DRIVER_VERSION
		 * before it asks whether control requests should use sockets. */
		uint32_t command = 0, request = 0;
		IOMemoryDescriptor *input = args->structureInputDescriptor;
		if (!input || input->getLength() != 0x3c30 || input->prepare() != kIOReturnSuccess) {
			return kIOReturnBadArgument;
		}
		bool read = input->readBytes(0, &command, 4) == 4 && input->readBytes(0x3c18, &request, 4) == 4;
		input->complete();
		if (!read || command != 0xc02869c9 || request != 43) {
			return kIOReturnUnsupported;
		}
		static const char version[] = "hakios: ath12k for the WCN7850";
		if (!args->structureOutput || args->structureOutputSize < sizeof(version)) {
			return kIOReturnNoSpace;
		}
		memcpy(args->structureOutput, version, sizeof(version));
		args->structureOutputSize = sizeof(version);
		return kIOReturnSuccess;
	}
	case 1: /* socket requests */
	case 5: /* IOUC events */
	case 7: /* kernel driver */
		if (!args->structureOutput || !args->structureOutputSize) {
			return kIOReturnBadArgument;
		}
		*(uint8_t *)args->structureOutput = selector == 5;
		args->structureOutputSize = 1;
		return kIOReturnSuccess;
	case 2:
		if (!state || !ring || !args->asyncWakePort || !args->asyncReference ||
		    args->asyncReferenceCount < 3 || args->asyncReferenceCount > kOSAsyncRef64Count) {
			return kIOReturnBadArgument;
		}
		halt();
		IOLockLock(eventLock);
		memcpy(notify, args->asyncReference, args->asyncReferenceCount * sizeof(notify[0]));
		next = listeners;
		listeners = this;
		listening = true;
		IOLockUnlock(eventLock);
		IOLog("HakiosWLAN: %s event listener registered\n", interface);
		return kIOReturnSuccess;
	case 3:
		return initialize();
	case 4:
		halt();
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}

void
IO80211APIUserClient::send(uint32_t code, const void *header, unsigned headerSize, const uint8_t *body, unsigned length)
{
	uint32_t *offsets = (uint32_t *)state->getBytesNoCopy();
	uint8_t *bytes = (uint8_t *)ring->getBytesNoCopy();
	/* Only the read cursor comes from userspace. Keep one word free so
	 * equal cursors always mean empty, even at an exact end-of-ring fit. */
	uint32_t read = __atomic_load_n(offsets, __ATOMIC_ACQUIRE);
	if (read >= capacity || (read & 3)) {
		return;
	}
	AwdlEvent event = {};
	event.marker = 0x57;
	event.code = code;
	event.length = (uint16_t)(headerSize + length);
	event.padding = (4 - (event.length & 3)) & 3;
	unsigned size = sizeof(event) + event.length + event.padding;
	unsigned tail = capacity - writeOffset;
	unsigned needed = size + (tail < size ? tail : 0);
	unsigned room = read > writeOffset ? read - writeOffset : tail + read;
	if (needed >= room) {
		return;
	}
	if (tail < size) {
		for (; writeOffset < capacity; writeOffset += 4) {
			*(uint32_t *)(bytes + writeOffset) = 0x50;
		}
		writeOffset = 0;
	}
	clock_sec_t seconds;
	clock_usec_t micros;
	clock_get_calendar_microtime(&seconds, &micros);
	event.seconds = seconds;
	event.microseconds = micros;
	event.sequence = ++sequence;
	memcpy(event.name, interface, sizeof(event.name));
	uint8_t *record = bytes + writeOffset;
	memcpy(record, &event, sizeof(event));
	memcpy(record + sizeof(event), header, headerSize);
	if (length) {
		memcpy(record + sizeof(event) + headerSize, body, length);
	}
	bzero(record + sizeof(event) + event.length, event.padding);
	writeOffset = (writeOffset + size) % capacity;
	__atomic_store_n(offsets + 1, writeOffset, __ATOMIC_RELEASE);
	IOReturn result = sendAsyncResult64WithOptions(notify, kIOReturnSuccess, nullptr, 0, kIOUserNotifyOptionCanDrop);
	if (result != kIOReturnSuccess) {
		IOLog("HakiosWLAN: AWDL notify failed: %x\n", result);
	}
}

static unsigned syncRole;

unsigned
HakiosAWDLRole(void)
{
	return __atomic_load_n(&syncRole, __ATOMIC_ACQUIRE);
}

void
lx_os_awdl_sync(unsigned role)
{
	if (!eventLock) {
		return;
	}
	IOLockLock(eventLock);
	/* A browse can end while the station thread waits for the ROC.
	 * A partial service removal must not stop the remaining browses. */
	if (!HakiosAWDLRequested()) {
		role = 0;
	} else if (!role) {
		IOLockUnlock(eventLock);
		return;
	}
	if (role != HakiosAWDLRole()) {
		__atomic_store_n(&syncRole, role, __ATOMIC_RELEASE);
		for (IO80211APIUserClient *client = listeners; client; client = client->next) {
			if (strcmp(client->interface, "awdl0") == 0) {
				client->send(46, &role, sizeof(role), nullptr, 0);
			}
		}
		IOLog("HakiosWLAN: AWDL sync role %u\n", role);
	}
	IOLockUnlock(eventLock);
}

void
lx_os_awdl_action(const unsigned char *frame, unsigned length, unsigned frequency, int signal, unsigned long long timestamp)
{
	if (!eventLock || length < 40 || length > 1500) {
		return;
	}
	AwdlAction action = {};
	memcpy(action.source, frame + 10, 6);
	memcpy(action.bssid, frame + 16, 6);
	action.version = 1;
	action.channel = frequency == 2437 ? 6 : (frequency - 5000) / 5;
	action.channelFlags = frequency == 2437 ? 0xa : 0x12;
	action.rssi = signal;
	action.macTime = (uint32_t)timestamp;
	action.tsf = timestamp;
	IOLockLock(eventLock);
	for (IO80211APIUserClient *client = listeners; client; client = client->next) {
		if (strcmp(client->interface, "awdl0") == 0) {
			client->send(48, &action, sizeof(action), frame + 24, length - 24);
		}
	}
	IOLockUnlock(eventLock);
}

/* An event of Wi-Fi Aware's interface (hakios.nan.c). */
void
HakiosNANEvent(uint32_t code, const void *data, unsigned length)
{
	if (!eventLock) {
		return;
	}
	IOLockLock(eventLock);
	for (IO80211APIUserClient *client = listeners; client; client = client->next) {
		if (strcmp(client->interface, "nan0") == 0) {
			client->send(code, data, length, nullptr, 0);
		}
	}
	IOLockUnlock(eventLock);
}

/* There is none (see the top); that somebody asked shows that the service was found. */
IOReturn
HakiosWLAN::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties, IOUserClient ** handler)
{
	static unsigned said;

	if (said++ < 8) {
		IOLog("HakiosWLAN: a user client of type %u is asked for: there is none\n", (unsigned) type);
	}
	return kIOReturnUnsupported;
}

/* attach, start, register: the service, or NULL */
static IOService *
publish(IOService * service, IOService * provider, const char * name)
{
	if (service == NULL || !service->attach(provider)) {
		OSSafeReleaseNULL(service);
		return NULL;
	}
	service->setName(name);
	if (!service->start(provider)) {
		service->detach(provider);
		service->release();
		return NULL;
	}
	service->registerService();
	return service;
}

/* Once, when the interface of a radio exists. */
void
HakiosWLANStart(const char * interface, const uint8_t * address)
{
	static IO80211Controller *radio;
	if (strcmp(interface, "nan0") == 0) {
		IO80211P2PInterface *aware = OSTypeAlloc(IO80211P2PInterface);
		if (!radio || !eventLock || !aware || !aware->init()) {
			OSSafeReleaseNULL(aware);
			return;
		}
		aware->setProperty(kIOUserClientClassKey, "IO80211APIUserClient");
		aware->setProperty("IOInterfaceName", interface);
		aware->setProperty("BSD Name", interface);
		aware->setProperty("IOInterfaceNamePrefix", "nan");
		aware->setProperty("IOInterfaceUnit", 0ULL, 32);
		aware->setProperty("IOInterfaceType", 6ULL, 32);
		aware->setProperty("IOMACAddress", (void *)address, 6);
		aware->setProperty("IO80211VirtualInterfaceRole", "WiFi-Aware Discovery");
		if (publish(aware, radio, "HakiosNAN")) {
			aware->release();
		}
		return;
	}
	if (strcmp(interface, "awdl0") == 0) {
		IO80211P2PInterface *peer = OSTypeAlloc(IO80211P2PInterface);
		if (!radio || !peer || !peer->init()) {
			OSSafeReleaseNULL(peer);
			return;
		}
		eventLock = IOLockAlloc();
		if (!eventLock) {
			peer->release();
			return;
		}
		peer->setProperty(kIOUserClientClassKey, "IO80211APIUserClient");
		peer->setProperty("IOInterfaceName", interface);
		peer->setProperty("BSD Name", interface);
		peer->setProperty("IOInterfaceNamePrefix", "awdl");
		peer->setProperty("IOInterfaceUnit", 0ULL, 32);
		peer->setProperty("IOInterfaceType", 6ULL, 32);
		peer->setProperty("IOMACAddress", (void *)address, 6);
		peer->setProperty("IO80211VirtualInterfaceRole", "AirLink");
		if (publish(peer, radio, "HakiosAWDL")) {
			peer->release();
		}
		return;
	}
	IOService * platform = IOService::getPlatform();
	IO80211Controller * controller = OSTypeAlloc(IO80211Controller);
	HakiosWLAN * wlan = OSTypeAlloc(HakiosWLAN);
	OSData * mac;
	OSNumber * number;

	if (platform == NULL || controller == NULL || wlan == NULL || !controller->init() || !wlan->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(wlan);
		IOLog("HakiosWLAN: cannot create the services\n");
		return;
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		controller->setProperty("IOMACAddress", mac);
		mac->release();
	}
	controller->setProperty("IOBuiltin", true);
	if ((controller = (IO80211Controller *) publish(controller, platform, "HakiosWLANController")) == NULL) {
		wlan->release();
		IOLog("HakiosWLAN: the controller did not start\n");
		return;
	}

	wlan->setProperty("IOInterfaceName", interface);
	wlan->setProperty("BSD Name", interface);
	wlan->setProperty("IOInterfaceNamePrefix", "en");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		wlan->setProperty("IOInterfaceType", number);
		number->release();
	}
	if ((number = OSNumber::withNumber((unsigned long long) (interface[2] - '0'), 32)) != NULL) {
		wlan->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	wlan->setProperty("IOBuiltin", true);
	wlan->setProperty("IOPrimaryInterface", true);
	wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
	if (publish(wlan, controller, "HakiosWLAN") == NULL) {
		IOLog("HakiosWLAN: the service did not start\n");
	} else {
		radio = controller;
		wlan->release();
	}
	controller->release();
}
