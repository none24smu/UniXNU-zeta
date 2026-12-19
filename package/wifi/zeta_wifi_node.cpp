// Surface Duo 2 (zeta): the "/wlan" device-tree node mip's GenericARMPE publishes (ci-wifi.patch,
// publishWlanNode) for wifid's IODeviceTree lookup, made here instead of in the platform expert.
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>

extern "C" void zeta_wifi_publish_wlan_node(void)
{
    IORegistryEntry *existing = IORegistryEntry::fromPath("/wlan", gIODTPlane);
    IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane);
    if (existing == nullptr && root != nullptr) {
        IORegistryEntry *wlan = new IORegistryEntry;
        if (wlan != nullptr && wlan->init()) {
            wlan->setName("wlan", gIODTPlane);
            wlan->setName("wlan");
            wlan->attachToParent(root, gIODTPlane);
        }
        OSSafeReleaseNULL(wlan);
    }
    OSSafeReleaseNULL(existing);
    OSSafeReleaseNULL(root);
}
