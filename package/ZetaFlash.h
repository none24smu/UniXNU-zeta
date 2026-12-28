/* The phone's flash with many commands at once, and the data disk on it (ZetaFlash.cpp) */
#pragma once
#include <IOKit/IOReturn.h>
class IOMemoryDescriptor; class IOService; struct IOStorageAttributes; struct IOStorageCompletion; struct IOBlockStorageDeviceExtent;
/* a system volume: where it begins and how long it is, in bytes, and the signed list of its blocks */
struct ZetaFlashWindow { uint64_t first, bytes; const void *view; };
extern "C" {
bool zeta_flash_window_io(const ZetaFlashWindow *window, IOMemoryDescriptor *memory, uint64_t block, uint64_t count, IOStorageCompletion *completion);
bool zeta_flash_take_over(uintptr_t controller, uint8_t *list);         /* nothing else may use the controller at that moment */
bool zeta_flash_on(void);
void zeta_flash_allow(unsigned which, uint64_t first, uint64_t blocks); /* 0 what NativeUfs may write, 1 the data disk: nothing else is ever written */
IOReturn zeta_flash_read(uint64_t lba, uint64_t blocks, void *to);
IOReturn zeta_flash_write(uint64_t lba, uint64_t blocks, const void *from, bool durable);
IOReturn zeta_flash_flush(void);
bool zeta_flash_disk_open(uint64_t userdata, uint64_t image_blocks, uint64_t limit);
bool zeta_flash_system(const ZetaFlashWindow *image);                   /* the file system in it becomes a partition of the SSD ... */
void zeta_flash_system_open(void);                                      /* ... that can be read from now on */
bool zeta_flash_is_system(uint64_t first);                              /* does that partition begin there? */
uint64_t zeta_flash_disk_blocks(void);                                  /* the partition with the data; 0: there is none */
uint64_t zeta_flash_disk_total(void);                                   /* the whole SSD; the calls below count from its first block */
IOReturn zeta_flash_disk_io(IOMemoryDescriptor *memory, uint64_t block, uint64_t blocks, IOStorageAttributes *attributes, IOStorageCompletion *completion);
IOReturn zeta_flash_disk_unmap(const IOBlockStorageDeviceExtent *extent, uint32_t count);
bool zeta_flash_last_words(const char *report, uint32_t length, const char *ring, uint32_t ring_size, uint32_t ring_at);  /* only when all has stopped */
void zeta_flash_tell_last_words(void);
IOService *zeta_ssd_publish(IOService *provider, uint64_t userdata, uint64_t image_blocks, uint64_t end);  /* ZetaSsd.cpp: the disk iOS sees */
bool zeta_ssd_system_volume(IOService *provider, const char *uuid);    /* `provider` is that disk, and the volume is in its signed system partition */
int zeta_flash_grow(IOService *disk);                                   /* the file system uses the whole disk; see there */
}
