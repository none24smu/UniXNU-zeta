// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by CpuFreqProbe.cpp, behind ZetaSkin.inc. The time of day. Without it iOS starts in 1970: no date on screen is right, no certificate valid, no message in order.
// The PMIC counts seconds for as long as the battery has charge (PMK8350 RTC, pmk8350.dtsi rtc@6100; the current value at 0x6148,
// rtc-pm8xxx.c), from no known date, and like the stock system this only reads it: what it is off by is kept in the flash
// (ZetaFlash.cpp), written again whenever the clock was set, by iOS from the network or by the computer over the USB shell (`date`).
// Before the first of them the time is that of the image's making (/chosen zeta-build-time, make-zeta-adt.py).
#include <IOKit/IODeviceTreeSupport.h>
extern "C" bool zeta_flash_clock(int64_t *offset, bool write) __attribute__((weak_import));
extern "C" uint64_t zeta_flash_disk_blocks(void) __attribute__((weak_import));
extern "C" void clock_set_calendar_microtime(clock_sec_t secs, clock_usec_t microsecs);
extern "C" void clock_get_calendar_microtime(clock_sec_t *secs, clock_usec_t *microsecs);

namespace {
int64_t gBuildTime, gClockOffset;
volatile bool gClockTold;

int64_t rtcSeconds() {
    static int apid = -2;
    if (apid == -2) apid = gSpmiCore.va && gSpmiObs.va && (rd32(gSpmiCore.va, 0) >> 28) == 5 ? spmiApid(0x061) : -1;
    if (apid < 0) return -1;
    uint8_t a[4], b[4];
    for (unsigned t = 0; t < 4; ++t)   // twice the same upper bytes: no carry in between
        if (spmiRead(apid, 0x48, a, 4) == 1 && spmiRead(apid, 0x48, b, 4) == 1 && !memcmp(a + 1, b + 1, 3))
            return (int64_t)((uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24);
    return -1;
}
int64_t calendar() {
    clock_sec_t s = 0;
    clock_usec_t us = 0;
    clock_get_calendar_microtime(&s, &us);
    return (int64_t)s;
}
void clockThread(void *, wait_result_t) {
    bool known = false;
    for (unsigned t = 0; t < 600 && zeta_flash_disk_blocks && !zeta_flash_disk_blocks(); ++t) IOSleep(50);
    const int64_t rtc = rtcSeconds();
    if (rtc >= 0 && zeta_flash_clock && zeta_flash_clock(&gClockOffset, false) && rtc + gClockOffset >= gBuildTime) {
        known = true;
        if (calendar() < rtc + gClockOffset) clock_set_calendar_microtime((clock_sec_t)(rtc + gClockOffset), 0);
    }
    IOLog("zeta-clock: %lld s, counter %lld, image of %lld, %s\n", calendar(), rtc, gBuildTime,
          known ? "kept since the last start" : rtc < 0 ? "no counter" : "not set yet");
    for (;;) {
        IOSleep(20000);
        const int64_t now = calendar(), count = rtcSeconds(), offset = now - count;
        // Set by someone since, not merely going on from the image's own time.
        const int64_t since = now - gBuildTime - (int64_t)(mach_absolute_time() / 19200000);
        if (count < 0 || (!known && !gClockTold && since > -120 && since < 120)) continue;
        if (known && offset - gClockOffset < 3 && gClockOffset - offset < 3) continue;
        if (now < gBuildTime || !zeta_flash_clock) continue;
        gClockOffset = offset;
        known = zeta_flash_clock(&gClockOffset, true);
        if (!known) continue;
        IOLog("zeta-clock: %lld s, kept\n", now);
    }
}
void clockStart() {
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        if (OSData *data = OSDynamicCast(OSData, chosen->getProperty("zeta-build-time")))
            if (data->getLength() == 8) memcpy(&gBuildTime, data->getBytesNoCopy(), 8);
        chosen->release();
    }
    if (calendar() < gBuildTime) clock_set_calendar_microtime((clock_sec_t)gBuildTime, 0);
    if (!gSpmiCore.va) mapRange(gSpmiCore, kSpmiCore, kSpmiCoreSize);
    if (!gSpmiObs.va) mapRange(gSpmiObs, kSpmiObserver, 0x10000);
    thread_t thread = nullptr;
    if (kernel_thread_start(clockThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
}
extern "C" int64_t zeta_clock(int64_t set) {
    if (set > 0) {clock_set_calendar_microtime((clock_sec_t)set, 0); gClockTold = true;}
    return calendar();
}
