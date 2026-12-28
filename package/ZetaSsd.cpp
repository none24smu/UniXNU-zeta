/*
 * Surface Duo 2 (zeta): the phone's flash as the SSD of an iPhone. ZetaFlash.cpp moves the blocks; this is the disk iOS sees.
 *
 * On an iPhone the system, preboot and data volumes are on one SSD, and iOS finds the phone's capacity by going from the volume at "/"
 * up to that SSD. So the system image (read-only, each block checked against the signed list) and the data are two partitions of one disk.
 * NativeUfs.cpp publishes it (patches/unixnu).
 */
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOMedia.h>
#include <IOKit/storage/IOPartitionScheme.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/types.h>
#include "ZetaFlash.h"

extern "C" void zeta_shell_line(const char *, ...);

namespace { char *text(const char *s) { return const_cast<char *>(s); } }

class ZetaSsd : public IOBlockStorageDevice {
	OSDeclareDefaultStructors(ZetaSsd)
public:
	bool start(IOService *provider) override;
	IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
	IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
	UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
	char *getVendorString() override { return text(""); }
	char *getProductString() override { return text("APPLE SSD AP0128Z"); }
	char *getRevisionString() override { return text("1.0"); }
	char *getAdditionalDeviceInfoString() override { return text(""); }
	IOReturn reportBlockSize(UInt64 *v) override { *v = 4096; return kIOReturnSuccess; }
	IOReturn reportMaxValidBlock(UInt64 *v) override { *v = zeta_flash_disk_total() - 1; return kIOReturnSuccess; }
	IOReturn reportEjectability(bool *v) override { *v = false; return kIOReturnSuccess; }
	IOReturn reportRemovability(bool *v) override { *v = false; return kIOReturnSuccess; }
	IOReturn reportWriteProtection(bool *v) override { *v = false; return kIOReturnSuccess; }
	IOReturn reportMediaState(bool *present, bool *changed) override { *present = true; if (changed) *changed = false; return kIOReturnSuccess; }
	IOReturn getWriteCacheState(bool *v) override { *v = true; return kIOReturnSuccess; }
	IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
	IOReturn doSynchronizeCache() override { return zeta_flash_flush(); }
	IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return zeta_flash_flush(); }
	IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 count, IOStorageUnmapOptions) override { return zeta_flash_disk_unmap(extents, count); }
	IOReturn doAsyncReadWrite(IOMemoryDescriptor *memory, UInt64 block, UInt64 count, IOStorageAttributes *attributes, IOStorageCompletion *completion) override { return zeta_flash_disk_io(memory, block, count, attributes, completion); }
};
OSDefineMetaClassAndStructors(ZetaSsd, IOBlockStorageDevice)

bool ZetaSsd::start(IOService *provider)
{
	if (!IOBlockStorageDevice::start(provider)) return false;
	setProperty("IOMaximumByteCountRead", 1ull << 20, 64); setProperty("IOMaximumByteCountWrite", 1ull << 20, 64);
	setProperty("IOMaximumSegmentCountRead", 256ull, 64); setProperty("IOMaximumSegmentCountWrite", 256ull, 64); setProperty("IOCommandPoolSize", 32ull, 32);
	if (OSDictionary *d = OSDictionary::withCapacity(2)) {
		d->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue); d->setObject(kIOStorageFeatureForceUnitAccess, kOSBooleanTrue);
		setProperty(kIOStorageFeaturesKey, d); d->release();
	}
	if (OSDictionary *d = OSDictionary::withCapacity(4)) {
		static const char *const c[][2] = { {"Product Name", "APPLE SSD AP0128Z"}, {"Medium Type", "Solid State"}, {"Physical Interconnect", "Apple Fabric"}, {"Physical Interconnect Location", "Internal"} };
		for (auto &pair : c) if (OSString *s = OSString::withCString(pair[1])) { d->setObject(pair[0], s); s->release(); }
		setProperty("Device Characteristics", d); setProperty("Protocol Characteristics", d); d->release();
	}
	registerService();
	return true;
}

static ZetaSsd *ssd;
extern "C" uint64_t zeta_container_blocks;        /* kpi_vfs.c: the system, preboot and data volumes report the whole SSD as their size */

/* What the last start has to tell needs USB; the file system needs its container to be there */
static void later(void *, wait_result_t)
{
	IOSleep(12000); zeta_flash_tell_last_words();
	IOSleep(48000); zeta_flash_grow(ssd);
}

/* Calls `found` for each IOMedia with this property */
template <class F> static void each_media(const char *key, const char *value, F found)
{
	OSDictionary *match = IOService::serviceMatching("IOMedia"); OSIterator *all = match ? IOService::getMatchingServices(match) : nullptr;
	OSSafeReleaseNULL(match);
	while (OSObject *o = all ? all->getNextObject() : nullptr) if (IOService *media = OSDynamicCast(IOService, o)) {
		OSString *s = OSDynamicCast(OSString, media->getProperty(key));
		if (s && s->isEqualTo(value)) found(media);
	}
	OSSafeReleaseNULL(all);
}

/* `userdata` and `end`: the blocks of the Android partition we live in. The disk and its data container come first, so that they are disk0 and disk1 */
extern "C" IOService *zeta_ssd_publish(IOService *provider, uint64_t userdata, uint64_t image_blocks, uint64_t end)
{
	if (OSDictionary *bsd = IOService::resourceMatching("IOBSD")) { if (IOService *s = IOService::waitForMatchingService(bsd, 60 * NSEC_PER_SEC)) s->release(); bsd->release(); }
	if (!zeta_flash_disk_open(userdata, image_blocks, end)) return nullptr;
	ssd = OSTypeAlloc(ZetaSsd);
	if (!ssd || !ssd->init(static_cast<OSDictionary *>(nullptr)) || !ssd->attach(provider) || !ssd->start(provider)) { ssd = nullptr; return nullptr; }
	zeta_container_blocks = zeta_flash_disk_total();
	bool there = false;
	for (int i = 0; i < 500 && !there; i++) { each_media(kIOBSDNameKey, "disk1", [&](IOService *) { there = true; }); if (!there) IOSleep(10); }
	thread_t t; if (kernel_thread_start(later, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
	return ssd;
}

/* The partition a volume of the SSD lies in; -1: it isn't on the SSD */
static int64_t partition_of(IOService *volume)
{
	for (IOService *p = volume; p; p = p->getProvider()) {
		OSNumber *base = OSDynamicCast(OSNumber, p->getProperty(kIOMediaBaseKey));
		if (!base || !p->getProperty(kIOMediaPartitionIDKey)) continue;
		for (IOService *up = p; up; up = up->getProvider()) if (up == ssd) return (int64_t)(base->unsigned64BitValue() / 4096);
	}
	return -1;
}

/* Is the one volume with this UUID in the signed system partition? The data partition may claim what it likes */
extern "C" bool zeta_ssd_system_volume(IOService *provider, const char *uuid)
{
	int good = 0, bad = 0;
	if (!ssd || provider != ssd) return false;
	each_media(kIOMediaUUIDKey, uuid, [&](IOService *v) { const int64_t first = partition_of(v); first >= 0 && zeta_flash_is_system((uint64_t)first) ? good++ : bad++; });
	return good == 1 && !bad;
}

/* ---- what the kernel asks before it mounts the data volume (kern_exec.c) ---------------------------------------------- */

extern "C" int native_ram_block_volume_seed(const char *uuid, dev_t *device, char *path, size_t size, uint64_t *base, uint64_t *bytes, uint8_t digest[32])
{
	int count = 0; *base = 0; *bytes = 0; bzero(digest, 32);
	for (int i = 0; i < 1000 && !count; i++) {
		each_media(kIOMediaUUIDKey, uuid, [&](IOService *v) {
			OSString *name = OSDynamicCast(OSString, v->getProperty(kIOBSDNameKey));
			OSNumber *mjr = OSDynamicCast(OSNumber, v->getProperty(kIOBSDMajorKey)), *mnr = OSDynamicCast(OSNumber, v->getProperty(kIOBSDMinorKey));
			const int64_t first = partition_of(v);
			if (!name || !mjr || !mnr || first < 0 || zeta_flash_is_system((uint64_t)first)) return;
			*device = makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()); snprintf(path, size, "/dev/%s", name->getCStringNoCopy()); count++;
		});
		if (!count) IOSleep(10);
	}
	*bytes = zeta_flash_disk_blocks() * 4096;
	return count == 1;
}
extern "C" int native_ios27_data_store_require_resume(uint64_t bytes) { return bytes && zeta_flash_disk_blocks() ? 0 : EIO; }
