// IONetworkStack as configd's interface namer sees it. Apple's one (IONetworkingFamily) names the interfaces of the drivers; here
// they are made with the BSD interface KPI and already have names. The namer wants the service all the same: until it has opened it,
// configd does not say that the registry has gone quiet, and whoever asks for the list of interfaces waits for minutes: wifid, and
// behind it SpringBoard, with the Apple logo on the screen. Ported from HackiOS drivers/iokit/MiniIONetworkStack.cpp.
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

extern "C" void zeta_network_stack_start(void);

class IONetworkStack : public IOService
{
	OSDeclareDefaultStructors(IONetworkStack);

public:
	bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

bool
IONetworkStack::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "IONetworkStackUserClient");
	setName("IONetworkStack");
	registerService();
	return true;
}

class IONetworkStackUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IONetworkStackUserClient);

public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

IOReturn
IONetworkStackUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

// "Name this interface": there is none of that kind.
IOReturn
IONetworkStackUserClient::setProperties(OSObject * properties)
{
	return kIOReturnUnsupported;
}

void
zeta_network_stack_start(void)
{
	IOService * resources = IOService::getResourceService();
	IONetworkStack * stack = OSTypeAlloc(IONetworkStack);
	if (resources == NULL || stack == NULL || !stack->init() || !stack->attach(resources)) {
		OSSafeReleaseNULL(stack);
		printf("IONetworkStack: not created\n");
		return;
	}
	if (!stack->start(resources)) {
		stack->detach(resources);
		printf("IONetworkStack: not started\n");
	} else {
		printf("IONetworkStack: ready\n");
	}
	stack->release();
}
