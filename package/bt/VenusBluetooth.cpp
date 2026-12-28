/* Real Venus controller identity for native bluetoothd's IORegistry lookup.
 * This is an IOService identity provider, not an Apple controller emulator. */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>

extern "C" bool VenusBluetoothIdentity(const uint8_t *address, bool ready);
extern "C" void VenusBluetoothNode(void);
class VenusBluetooth : public IOService {
    OSDeclareDefaultStructors(VenusBluetooth);
};
OSDefineMetaClassAndStructors(VenusBluetooth, IOService);
static VenusBluetooth *identity;

bool VenusBluetoothIdentity(const uint8_t *address, bool ready) {
    if (!address) {
        if (identity) identity->setProperty("VenusTransportReady", false);
        return false;
    }
    uint8_t public_order[6];
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 6; i++) { public_order[i] = address[5 - i]; nonzero |= address[i]; }
    if (!nonzero || (public_order[0] & 1)) return false;
    if (!identity) {
        IOService *platform = IOService::getPlatform();
        IORegistryEntry *armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
        VenusBluetooth *made = OSTypeAlloc(VenusBluetooth);
        if (!platform || !armio || !made || !made->init()) {
            OSSafeReleaseNULL(armio); OSSafeReleaseNULL(made); return false;
        }
        made->setName("bluetooth");
        OSData *name = OSData::withBytes("bluetooth", sizeof("bluetooth"));
        OSData *compatible = OSData::withBytes("qcom,wcn6851-bt", sizeof("qcom,wcn6851-bt"));
        if (!name || !compatible) {
            OSSafeReleaseNULL(name); OSSafeReleaseNULL(compatible);
            armio->release(); made->release(); return false;
        }
        made->setProperty("device_type", name);
        made->setProperty("name", name); made->setProperty("compatible", compatible);
        name->release(); compatible->release();
        made->setProperty("local-mac-address", public_order, sizeof(public_order));
        /* 9, "APPLE PCIE", what the iPhone Duo's device tree says: bluetoothd then drives the radio as that phone's own,
         * through the services of Centauri.cpp. */
        uint32_t encoding = 9;
        made->setProperty("transport-encoding", &encoding, sizeof(encoding));
        made->setProperty("VenusTransportReady", ready);
        if (!made->attach(platform)) { armio->release(); made->release(); return false; }
        if (!made->attachToParent(armio, gIODTPlane) || !made->start(platform)) {
            made->detachFromParent(armio, gIODTPlane); made->detach(platform);
            armio->release(); made->release(); return false;
        }
        armio->release();
        made->registerService(); identity = made;
        IOLog("VenusBluetooth: real device identity published; address omitted; transport ready=%u\n", ready);
    } else {
        identity->setProperty("local-mac-address", public_order, sizeof(public_order));
        identity->setProperty("VenusTransportReady", ready);
    }
    return true;
}

/* Before the first program runs, as /arm-io/bluetooth of an iPhone's device tree: bluetoothd ends itself when the node is not there, and
 * is started again only later. The address is the one of the device tree (/chosen mac-address-bluetooth0) until the radio has told its own. */
void VenusBluetoothNode(void) {
    if (identity) return;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *address = chosen ? OSDynamicCast(OSData, chosen->getProperty("mac-address-bluetooth0")) : NULL;
    if (address && address->getLength() == 6) {
        const uint8_t *a = (const uint8_t *)address->getBytesNoCopy();
        uint8_t radio_order[6];
        for (unsigned i = 0; i < 6; i++) radio_order[i] = a[5 - i];
        (void)VenusBluetoothIdentity(radio_order, false);
    }
    OSSafeReleaseNULL(chosen);
}
