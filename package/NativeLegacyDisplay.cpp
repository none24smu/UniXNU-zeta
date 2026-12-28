// SPDX-License-Identifier: BSD-2-Clause-Patent
// The GOP display of the Surface Duo 2 (zeta): UniXNU drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp and
// UniXNU-sheng package/LegacyDisplayProbe.cpp, ported to the macOS 26 KDK (25F84) IOMobileGraphicsFamily that zeta
// prelinks. sheng compiles a C++ subclass against the fixed addresses of its iOS 17 kernelcache; zeta's prelink places
// the family's data after the kernel, so this binds the original class by name at run time instead
// (native_kext_symbol, UniXNU patches/xnu-12377/native-legacy-display.patch). The real IOMobileFramebufferLegacy is
// built with its own operator new and constructor; a copy of its vtable carries sheng's overrides at the KDK slots,
// each checked against its symbol first, and calls the original methods through the saved slots. The firmware
// framebuffer (UEFI GOP, one panel lit by the firmware) is the scanout; frames are CPU copies, as on sheng.
// State lives beside each object (Display), so a second panel can be a second instance.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <mach/mach_time.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
#include <libkern/libkern.h>
#include <kern/debug.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" uintptr_t native_kext_symbol(const char *bundleID, const char *symbol);
// The boot progress page (package/BootProgress.c) repaints the panel until the system owns it.
extern "C" int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern "C" void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern "C" boolean_t ml_get_interrupts_enabled(void);
extern "C" boolean_t ml_at_interrupt_context(void);
extern "C" int proc_selfpid(void);
extern "C" void proc_name(int pid, char *buf, int size);
extern "C" void native_legacy_display_late_probe(void);
extern "C" void native_keystore_probe(void);
extern "C" void sheng_cpufreq_probe(void);
extern "C" void sheng_cpufreq_poll(void);
extern "C" void zeta_soc_health(void);
extern "C" void zeta_cpufreq_thermal(void);
extern "C" void zeta_hid_input_probe(void);
extern "C" void zeta_touch_probe(void);
extern "C" void sheng_gpu_power_probe(void);
extern "C" void zeta_shell_start(void) __attribute__((weak_import));
extern "C" void zeta_dsi_survey(volatile unsigned char *mdp);
extern "C" void zeta_panel_between_frames(void);   // DsiPanel.cpp
extern "C" bool zeta_panel_waiting(void);
extern "C" unsigned zeta_panel_hz(unsigned hz);
extern "C" bool zeta_panel_asleep(void);
extern "C" void zeta_panel_power(bool on);
extern "C" bool zeta_panel_first_frame(void);
extern "C" void zeta_panel_show(void);
extern "C" void zeta_panel_nits(uint32_t fixed);   // ZetaBacklight.cpp
extern "C" uint64_t mach_continuous_time(void);
// The GPU hand-off presenter (UniXNU drivers/NativeMobileDisplay/NativeGOPPresenter.cpp, sheng-fb-gpu=1).
extern "C" IOService *native_gop_presenter_create(void);
extern "C" void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
// Whether the next offered frame may be shown from its own image, without the copy (NativeGOPPresenter.cpp).
extern "C" volatile uint32_t native_gop_direct __attribute__((weak_import));
extern "C" bool native_gop_gpu_offer(IOService *presenter, void *display, IOMemoryDescriptor *, uint64_t stride, uint32_t width,
    uint32_t height);

namespace {
const char kFamily[] = "com.apple.iokit.IOMobileGraphicsFamily";
const char kSurfaceKext[] = "com.apple.iokit.IOSurface";

// IOMobileFramebufferLegacy vtable, KDK 25F84: slot N is the word at vptr + 8 * N; 473 slots, then a zero word.
constexpr unsigned kSlots = 473;
enum : unsigned {
    kFree = 22, kRegisterService = 188, kStart = 190, kStop = 191, kNewUserClient = 245, kSetPowerState = 259,
    kSetProperties = 100, kIsMainDisplay = 289, kGetDotPitch = 293, kStartHardware = 401, kSwapBegin = 403, kSwapComplete = 408,
    kVerifySwap = 409, kPowerAction = 469,
    // Pure in IOMobileFramebufferService; sheng's iOS 17 slots 213 and 337 in the same order.
    kSupportedFrameInfo = 319, kCollectCompletionReports = 452,
    // Pure: disp_has_no_clients_gated asks it before reprogramDisplayWithDummySwap_gated (slot 454).
    kWantsDummySwap = 460,
};
// The other pure slots (sheng 211, 245, 246, 306, 307, 338, 345): no GOP contract, so they stop with the caller.
constexpr unsigned kGuarded[] = {317, 352, 353, 419, 420, 453};
struct SlotName {unsigned slot; const char *symbol;};
const SlotName kOverridden[] = {
    {kFree, "__ZN25IOMobileFramebufferLegacy4freeEv"},
    {kStart, "__ZN25IOMobileFramebufferLegacy5startEP9IOService"},
    {kStop, "__ZN25IOMobileFramebufferLegacy4stopEP9IOService"},
    {kNewUserClient, "__ZN25IOMobileFramebufferLegacy13newUserClientEP4taskPvjPP12IOUserClient"},
    {kSetProperties, "__ZN25IOMobileFramebufferLegacy13setPropertiesEP8OSObject"},
    {kSetPowerState, "__ZN25IOMobileFramebufferLegacy13setPowerStateEmP9IOService"},
    {kIsMainDisplay, "__ZNK25IOMobileFramebufferLegacy15is_main_displayEv"},
    {kGetDotPitch, "__ZN25IOMobileFramebufferLegacy13get_dot_pitchEPj"},
    {kStartHardware, "__ZN25IOMobileFramebufferLegacy14start_hardwareEv"},
    {kSwapBegin, "__ZN25IOMobileFramebufferLegacy16swap_begin_gatedEv"},
    {kSwapComplete, "__ZN25IOMobileFramebufferLegacy19swap_complete_gatedEv"},
    {kVerifySwap, "__ZN25IOMobileFramebufferLegacy11verify_swapEP18IOMFBSwapIORequest"},
    {kPowerAction, "__ZN25IOMobileFramebufferLegacy34do_power_state_change_action_gatedEPNS_12pstatechgreqEb"},
};
// Instance and request offsets from the KDK disassembly.
constexpr size_t kWidth = 0x1900, kHeight = 0x1904;            // get_display_size
constexpr size_t kCurrentSwap = 0x1790;                          // swap_complete_gated(bool)
// swap_queue_finalize_gated moves a verified request from swap_start_gated's queue (+0x17a8) into this tail queue,
// then calls swap_begin_gated: the backend takes its swaps here (swap_wait and swap_expiration walk it too).
constexpr size_t kReadyHead = 0x1798, kReadyTail = 0x17a0;
constexpr size_t kRequestNext = 0xc78, kRequestPrevious = 0xc80;
constexpr size_t kRequestSurfaces = 0xac0;                       // swap_submit, three layers
constexpr unsigned kLayers = 3;
constexpr size_t kRequestSwapID = 0x334, kRequestUpdated = 0x338;
constexpr size_t kVsyncClients = 0x1808;                        // notification list, type 5 (swap_notify_dispatch_gated)
// What is really powered, the controller and the panel ("IOMFB power info ..."): the panel's driver writes them, nothing in the family
// does. While the first is 0 on a display that switches its power, swap_wait_gated refuses every wait and the render server stops drawing.
constexpr size_t kControllerPowered = 0x1924, kPanelPowered = 0x1928;
constexpr size_t kSwitchesPower = 0x8c;                         // cleared by start; without it request_power_change is refused
constexpr size_t kNotifyLists = 0x17b8;                         // add_notification_gated: one list per type 0..7, 16 bytes

struct Binding {
    void *(*allocate)(size_t);
    void (*construct)(void *, const OSMetaClass *);
    const OSMetaClass *meta;
    const uintptr_t *vtable;
    uint64_t (*width)(const OSObject *), (*height)(const OSObject *);
    uint64_t (*rowBytes)(const OSObject *), (*allocSize)(const OSObject *);
    uint32_t (*format)(const OSObject *), (*planes)(const OSObject *);
    IOMemoryDescriptor *(*memory)(const OSObject *);
    // The original vsync sender: posts (timestamp, continuous time, interval) to every vsync client.
    void (*vsyncNotify)(IOService *, uint64_t, uint64_t, uint64_t);
};
Binding gBind;
// The vtable copy: two header words, the slots, the terminating zero.
uintptr_t gTable[2 + kSlots + 1];
uintptr_t gOriginal[kSlots];

struct Display {
    IOService *object;
    IOMemoryMap *mapping;
    uint32_t width, height, rowBytes;
    bool primary, logicalPM, transferred, kicking, rekick;
    const void *validated[8];
    unsigned logged, presented, stalls, notifyMask;
    // sheng-vsync=<Hz>: a work-loop timer stands in for the vblank the GOP scanout does not have.
    IOTimerEventSource *vsyncTimer;
    uint64_t vsyncInterval, vsyncNext;
    unsigned vsyncHz, vsyncSent;
    bool vsyncArmed;
    // sheng-fb-gpu=1: the swap the GPU copy is writing, when its offer began, and one CPU copy after a failed GPU copy.
    const void *gpuRequest;
    uint64_t gpuBegun;
    bool gpuBypass;
};
// iOS finds an iPhone Duo by its two built-in screens. The inner one is this phone's two panels. The outer one is only described and
// never lit: it accepts pictures of 1398x2034, reports them as shown and draws nothing. iOS tells the two apart by IOMFBUUID.
Display gDisplays[2];
Display &gInner = gDisplays[0], &gOuter = gDisplays[1];
constexpr uint32_t kOuterWidth = 1398, kOuterHeight = 2034, kOuterRowBytes = 1408 * 4;
constexpr const char kInnerUUID[] = "BF0DC480-5EE2-4EC1-B02B-C75E94759832", kOuterUUID[] = "1C896A2B-F0D7-405C-8D0F-66E4B80AD044";
// Where a present's time goes (sheng's native_legacy_copy_timing_observed, split): mapping the surface, waiting for the
// scanout, the copy, and the gap since the previous present. Counter ticks, summed per 15 s watch and then cleared.
// zeta-copy=1 adds the rows each path copied (aperture, surface map) and the first row a present fell back at.
struct PresentTiming {uint64_t n, map, mapMax, wait, waitMax, copy, copyMax, copyMin, gaps, gap, gapMin, last;
                      uint64_t apertureRows, mapRows, fallbackRow;};
PresentTiming gTiming;
// The GPU hand-off's presents per watch: offers taken, copies reported done and failed (the CPU then copied the swap), the
// time from the offer to the reported copy, and the gap between presents.
struct GpuTiming {uint64_t offers, done, failed, copy, copyMax, gaps, gap, gapMin, last; int lastStatus;};
GpuTiming gGpu;
// When the last pictures of the inner screen came to the front of the queue and when they were on it (shell: frames).
constexpr unsigned kFrameLog = 512;
// Marks for XNU's event recorder (shell: trace), nothing while it is off: a refresh, a picture handed over, and on the screen.
extern "C" void kernel_debug(uint32_t debugid, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
enum : uint32_t {kTraceRefresh = 0xa0020004, kTraceHandedOver = 0xa0020008, kTraceShown = 0xa002000c};
struct FrameTimes {uint64_t begun, shown; uint32_t swap;} gFrames[kFrameLog];
unsigned gFrameCount;
void frameShown(uint32_t swap, uint64_t begun) {
    kernel_debug(kTraceShown, swap, begun, 0, 0, 0);
    gFrames[gFrameCount % kFrameLog] = {begun, mach_absolute_time(), swap};
    __atomic_store_n(&gFrameCount, gFrameCount + 1, __ATOMIC_RELEASE);
}
IOService *gHandoff;
void timingAdd(uint64_t &sum, uint64_t &max, uint64_t ticks) {
    sum += ticks;
    if (ticks > max) max = ticks;
}

Display *displayFor(const void *object) {
    for (auto &display : gDisplays) {
        if (display.object == object) return &display;
    }
    return nullptr;
}
unsigned bootArg(const char *name) {
    unsigned value = 0;
    PE_parse_boot_argn(name, &value, sizeof(value));
    return value;
}
template <typename T> T original(unsigned slot) {return reinterpret_cast<T>(gOriginal[slot]);}

// zeta-span=1: one display across both panels, the way the stock Surface Duo 2 firmware presents them (vendor
// libsdmcore DisplayBuiltInPair: the two built-in DSI displays form one tiled primary, tile 0 left and tile 1 right,
// layers cut around the hinge of vendor.display.bezel_size = 66 pixels). The framebuffer is 2 * 1344 + 66 wide in
// the firmware's display reservation (uefi-zeta MemoryMapLib "Display Reserved" 0xE1000000, 0x2300000; its last page
// carries the DSI1 command packets, package/DsiPanel.cpp). The left panel scans columns 0..1343, the right panel
// (VIG1, crop x 1410) columns 1410..2753; the hinge columns are never shown. zeta-span-hinge=<n> overrides the 66.
// Boot with sheng-banner=0: the boot-progress live diagnostics banner keeps the GOP geometry (row 5376) and would paint
// sheared bands of stripes and noise across the wide frame.
constexpr uint64_t kDisplayReserved = 0xe1000000, kDisplayReservedLength = 0x2300000;
struct Span {bool on; uint32_t panel, hinge, rowBytes;};
Span gSpan;
void spanVideo(PE_Video &video) {
    if (bootArg("zeta-span") != 1 || video.v_baseAddr != kDisplayReserved || !video.v_width || video.v_width > 2048) return;
    const uint32_t hinge = bootArg("zeta-span-hinge") ? bootArg("zeta-span-hinge") : 66;
    const uint64_t width = 2ULL * video.v_width + hinge, rowBytes = (width * 4 + 255) & ~255ULL;
    if (hinge > 512 || rowBytes * video.v_height > kDisplayReservedLength - 0x1000) return;
    gSpan = {true, (uint32_t)video.v_width, hinge, (uint32_t)rowBytes};
    video.v_width = width;
    video.v_rowBytes = rowBytes;
}
template <typename T> T field(const void *object, size_t offset) {
    T value;
    memcpy(&value, reinterpret_cast<const unsigned char *>(object) + offset, sizeof(value));
    return value;
}
template <typename T> void setField(void *object, size_t offset, T value) {
    memcpy(reinterpret_cast<unsigned char *>(object) + offset, &value, sizeof(value));
}
bool isValidated(Display *display, const void *request) {
    if (!request) return false;
    for (auto entry : display->validated) {
        if (entry == request) return true;
    }
    return false;
}
void removeValidated(Display *display, const void *request) {
    for (auto &entry : display->validated) {
        if (entry == request) entry = nullptr;
    }
}
void addValidated(Display *display, const void *request) {
    if (isValidated(display, request)) return;
    for (auto &entry : display->validated) {
        if (!entry) {entry = request; return;}
    }
    display->validated[0] = request;
}

// The firmware lit the panel: the original state setter (slot 469, request {skip requested, requested, skip
// powered, powered, changed}) with only the powered word named, as sheng's announcePoweredByFirmware.
struct StateRequest {uint32_t skipRequested, requested, skipPowered, powered; uint8_t changed; uint8_t pad[11];};
void announcePoweredByFirmware(IOService *self) {
    StateRequest request = {1, 0, 0, 1, 1, {}};
    original<int (*)(IOService *, StateRequest *, bool)>(kPowerAction)(self, &request, false);
}

// The original queue keeps the ready head until its backend takes it; sheng's activateOnlyPendingSwap moves it
// to the current-swap slot for the unchanged completion body.
bool activateOnlyPendingSwap(IOService *self, const void *request) {
    auto object = reinterpret_cast<unsigned char *>(self);
    const void *current = field<const void *>(self, kCurrentSwap), *head = field<const void *>(self, kReadyHead);
    const void *tail = field<const void *>(self, kReadyTail);
    if (!request || current || head != request) return false;
    const void *next = field<const void *>(request, kRequestNext), *previous = field<const void *>(request, kRequestPrevious);
    if (previous != object + kReadyHead) return false;
    if (next) {
        setField<const void *>(const_cast<void *>(next), kRequestPrevious, object + kReadyHead);
    } else if (tail != reinterpret_cast<const unsigned char *>(request) + kRequestNext) {
        return false;
    }
    setField(self, kCurrentSwap, request);
    if (next) {
        setField(self, kReadyHead, next);
    } else {
        setField<const void *>(self, kReadyHead, nullptr);
        setField<const void *>(self, kReadyTail, object + kReadyHead);
    }
    return true;
}

bool bgra(uint32_t format, uint32_t planes) {
    return (format == 0x42475241 && !planes) || (format == 0x26424741 && planes <= 1);
}
bool surfaceBounds(uint32_t width, uint32_t height, uint64_t stride, uint64_t allocation, uint64_t bytes) {
    if (!width || !height || width > 16384 || height > 16384 || stride < (uint64_t)width * 4 || stride > UINT64_MAX / height)
        return false;
    return allocation >= stride * height && bytes >= allocation;
}

void kick(IOService *self);

// Release the standard XNU video console as well as the optional diagnostic
// painter. The console otherwise retains the firmware's single-panel pitch
// after the compositor begins presenting the spanned two-panel framebuffer.
static bool releaseBootConsole() {
    static unsigned state;
    unsigned expected = 0;
    if (__atomic_compare_exchange_n(&state, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        int status = PE_initialize_console(nullptr, kPEReleaseScreen);
        __atomic_store_n(&state, status ? 0U : 2U, __ATOMIC_RELEASE);
        return status == 0;
    }
    return expected == 2;
}

// Yield to an in-flight diagnostic writer, never spin on a preempted one.
bool prepareScanout() {
    if (ml_at_interrupt_context() || !ml_get_interrupts_enabled()) return false;
    if (!boot_progress_prepare_scanout) return releaseBootConsole();
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        if (boot_progress_prepare_scanout()) return releaseBootConsole();
        IOSleep(1);
    }
    if (boot_progress_cancel_scanout) boot_progress_cancel_scanout();
    return false;
}

// Snapdragon command-mode hand-off (SM8350 DPU 7.0; Surface Duo 2 "elgin" sync-cmd DSI panels). A command-mode panel
// keeps its own frame: the DPU sends one from memory only on CTL_START, or on every tear-check pass while the INTF
// autorefresh runs, so scanout stores alone never reach the glass. Offsets: vendor msm-5.4 sde_hw_ctl.c and
// sde_hw_intf.c, bases from lahaina-sde-common.dtsi (relative to the MDP at 0x0ae00000).
// zeta-dpu=1 logs the state the firmware left; zeta-dpu=2 also drives it (autorefresh, else CTL_START per present);
// zeta-dpu=3 stops autorefresh and sends a frame per present and every 500 ms instead, so a frame an underrun broke
// is replaced without fetching 60 frames a second. zeta-qos=1 programs the vendor fetch QoS on the scanout pipe.
constexpr uint64_t kMdpPhysical = 0x0ae00000, kMdpLength = 0x90000;
constexpr size_t kCtlBase = 0x16000, kIntfBase = 0x35000, kBlockStride = 0x1000;
constexpr unsigned kCtls = 6, kDsiInterfaces = 0x6;               // CTL_INTF_ACTIVE bits for INTF_1 and INTF_2
constexpr size_t kCtlFlush = 0x18, kCtlStart = 0x1c, kCtlStatus = 0x64, kCtlIntfActive = 0xf4;
constexpr size_t kIntfTiming = 0x0, kIntfFrameCount = 0xac, kIntfLineCount = 0xb0, kIntfStatus = 0x26c,
    kIntfTearCheck = 0x284, kIntfTearLineCount = 0x2b0, kIntfAutorefresh = 0x2b4;
constexpr uint32_t kAutorefreshEnable = 1U << 31;
// Source pipes (sde_hw_sspp.c): VIG0-3 and DMA0-3 at the catalog offsets plus the MDP's 0x1000.
constexpr size_t kPipes[] = {0x5000, 0x7000, 0x9000, 0xb000, 0x25000, 0x27000, 0x29000, 0x2b000};
constexpr size_t kPipeSize = 0x0, kPipeAddress = 0x14, kPipeStride = 0x24, kPipeFormat = 0x30;
// The MDP fetches through the apps SMMU (SMMU-500 at 0x15000000, uefi-zeta MemoryMapLib "SMMU"); the UEFI keeps the
// display streams 0x820, 0x821 and 0xC21 attached to the context bank ABL set up (LahainaPkg PlatformSec).
constexpr uint64_t kSmmuPhysical = 0x15000000, kSmmuLength = 0xd0000;
// Link health (vendor sde_hw_interrupts.c, sde_hwio.h, lahaina-sde-common.dtsi). The underruns are in the MDP top
// interrupt status (top 0x1000 + 0x14, clear + 0x18; latched whatever the enable): INTF_n underrun bit 24 + 2n,
// vsync 25 + 2n. INTF block interrupts (SFI, programmable line) at INTF + 0x1c4/0x1c8; tear interrupts at
// 0x35800 + intf * 0x1000 (+4 status, +8 clear). DSI0 6G controller at 0x0ae94000, registers shifted by 4: status0,
// FIFO, ack error, lane status, DLN0 PHY error, timeout, int ctrl.
constexpr size_t kTopIntrStatus = 0x1014, kTopIntrClear = 0x1018;
constexpr size_t kIntfIntrStatus = 0x1c4, kIntfIntrClear = 0x1c8, kTearIntr = 0x35800;
constexpr uint64_t kDsi0Physical = 0x0ae94000, kDsiLength = 0x400;
constexpr size_t kDsiRegisters[] = {0x0, 0x4, 0x8, 0x10, 0x68, 0xa8, 0xb8, 0xc0, 0x114, 0x120};
constexpr uint16_t kMdpStreams[] = {0x820, 0x821, 0xc21};

struct Dpu {
    IOMemoryDescriptor *memory, *smmuMemory, *dsiMemory;
    IOMemoryMap *map, *smmuMap, *dsiMap;
    volatile unsigned char *base, *smmu, *dsi;
    IOTimerEventSource *watch, *light;
    unsigned watched, ticks, healthLogs, underruns;
    uint64_t lastStart;
    uint32_t pending;                                               // PP done bits of the transfer in flight
    unsigned transferTimeouts;
    uint32_t dsiLast[sizeof(kDsiRegisters) / sizeof(kDsiRegisters[0])];
    unsigned mode, ctlMask, intfMask, starts;
    bool autorefresh;
};
Dpu gDpu;

uint32_t dpuRead(size_t offset) {return *reinterpret_cast<volatile uint32_t *>(gDpu.base + offset);}
void dpuWrite(size_t offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(gDpu.base + offset) = value;
    __asm__ volatile ("dsb sy" ::: "memory");
}
void dpuDump(const char *when) {
    if (!gDpu.base) return;
    for (unsigned intf = 1; intf <= 2; ++intf) {
        const size_t block = kIntfBase + intf * kBlockStride;
        IOLog("zeta-dpu: %s intf %u timing %#x status %#x frame %u line %u tear %#x tear-line %u autorefresh %#x\n",
            when, intf, dpuRead(block + kIntfTiming), dpuRead(block + kIntfStatus), dpuRead(block + kIntfFrameCount),
            dpuRead(block + kIntfLineCount), dpuRead(block + kIntfTearCheck), dpuRead(block + kIntfTearLineCount),
            dpuRead(block + kIntfAutorefresh));
    }
    for (unsigned ctl = 0; ctl < kCtls; ++ctl) {
        const size_t block = kCtlBase + ctl * kBlockStride;
        const uint32_t active = dpuRead(block + kCtlIntfActive);
        if (active) {
            IOLog("zeta-dpu: %s ctl %u intf-active %#x flush %#x start %#x status %#x\n", when, ctl, active,
                dpuRead(block + kCtlFlush), dpuRead(block + kCtlStart), dpuRead(block + kCtlStatus));
        }
    }
    for (size_t pipe : kPipes) {
        const uint32_t address = dpuRead(pipe + kPipeAddress);
        if (address) {
            IOLog("zeta-dpu: %s pipe %#lx address %#x size %#x stride %#x format %#x unpack %#x op %#x fetch %#x\n",
                when, pipe, address, dpuRead(pipe + kPipeSize), dpuRead(pipe + kPipeStride), dpuRead(pipe + kPipeFormat),
                dpuRead(pipe + 0x34), dpuRead(pipe + 0x38), dpuRead(pipe + 0x48));
            // Fetch QoS (sde_hw_sspp.c): danger 0x60, safe 0x64, creq 0x68 / 0x74 0x78 (64-bit), qos ctrl 0x6c.
            IOLog("zeta-dpu: %s pipe %#lx danger %#x safe %#x creq %#x %#x %#x qos %#x\n", when, pipe,
                dpuRead(pipe + 0x60), dpuRead(pipe + 0x64), dpuRead(pipe + 0x68), dpuRead(pipe + 0x74),
                dpuRead(pipe + 0x78), dpuRead(pipe + 0x6c));
        }
    }
    // Layer mixers LM_0..LM_5 (catalog 0x44000 + n * 0x1000, plus the MDP's 0x1000): op mode, output size, border
    // colour and stage 0/1 blend op with foreground and background alpha (sde_hw_lm.c).
    for (unsigned mixer = 0; mixer < 6; ++mixer) {
        const size_t block = 0x45000 + mixer * kBlockStride;
        const uint32_t size = dpuRead(block + 0x04);
        if (!size) continue;
        IOLog("zeta-dpu: %s lm %u op %#x size %#x border %#x %#x blend0 %#x %#x %#x blend1 %#x %#x %#x\n", when,
            mixer, dpuRead(block), size, dpuRead(block + 0x08), dpuRead(block + 0x10), dpuRead(block + 0x20),
            dpuRead(block + 0x24), dpuRead(block + 0x28), dpuRead(block + 0x38), dpuRead(block + 0x3c),
            dpuRead(block + 0x40));
    }
    if (!gDpu.smmu) return;
    auto smmu32 = [](size_t offset) {return *reinterpret_cast<volatile uint32_t *>(gDpu.smmu + offset);};
    auto smmu64 = [](size_t offset) {return *reinterpret_cast<volatile uint64_t *>(gDpu.smmu + offset);};
    const uint32_t id0 = smmu32(0x20), id1 = smmu32(0x24);
    const unsigned pageShift = (id1 & (1U << 31)) ? 16 : 12, pages = 1U << (((id1 >> 28) & 7) + 1);
    for (unsigned group = 0; group < (id0 & 0xff); ++group) {
        const uint32_t smr = smmu32(0x800 + 4 * group);
        if (!(smr & (1U << 31))) continue;
        const uint16_t id = smr & 0xffff, mask = (smr >> 16) & 0x7fff;
        bool display = false;
        for (uint16_t stream : kMdpStreams) display |= ((stream & ~mask) == (id & ~mask));
        if (!display) continue;
        const uint32_t s2cr = smmu32(0xc00 + 4 * group);
        const unsigned bank = s2cr & 0xff;
        const size_t cb = ((size_t)pages + bank) << pageShift;
        if (cb + 0x68 > kSmmuLength) continue;
        IOLog("zeta-dpu: %s smmu smr %u id %#x mask %#x s2cr %#x cb %u sctlr %#x ttbr0 %#llx tcr %#x fsr %#x far %#llx\n",
            when, group, id, mask, s2cr, bank, smmu32(cb + 0x0), smmu64(cb + 0x20), smmu32(cb + 0x30), smmu32(cb + 0x58),
            smmu64(cb + 0x60));
    }
}
// What the scanout memory holds: a 1/256 sample with lit and red-dominant counts, their bounds and a checksum.
void scanoutSample(const char *when, const Display &display) {
    if (!display.mapping) return;
    auto base = reinterpret_cast<const volatile unsigned char *>(display.mapping->getVirtualAddress());
    unsigned lit = 0, red = 0, transparent = 0, opaque = 0, samples = 0;
    uint32_t left = UINT32_MAX, top = UINT32_MAX, right = 0, bottom = 0, sum = 0;
    for (uint32_t row = 0; row < display.height; row += 16) {
        auto line = reinterpret_cast<const volatile uint32_t *>(base + (uint64_t)row * display.rowBytes);
        for (uint32_t x = 0; x < display.width; x += 16, ++samples) {
            const uint32_t pixel = line[x];
            sum = (sum << 5 | sum >> 27) ^ pixel;
            if (!(pixel >> 24)) transparent++;
            else if (pixel >> 24 == 0xff) opaque++;
            if (!(pixel & 0x00ffffffU)) continue;
            lit++;
            const uint32_t b = pixel & 0xff, g = (pixel >> 8) & 0xff, r = (pixel >> 16) & 0xff;
            if (r > 2 * g && r > 2 * b) red++;
            if (x < left) left = x;
            if (x > right) right = x;
            if (row < top) top = row;
            if (row > bottom) bottom = row;
        }
    }
    IOLog("zeta-display: %s scanout %u/%u lit, %u red, alpha 0 %u ff %u, bounds %u,%u-%u,%u, sum %#x\n", when, lit,
        samples, red, transparent, opaque, lit ? left : 0, lit ? top : 0, right, bottom, sum);
}
// Ping-pong done in the MDP top interrupt status (sde_hw_interrupts.c SDE_INTR_PING_PONG_n_DONE): the panel has taken
// the whole frame of a command-mode transfer. CTL_n drives PP_n here (DsiPanel.cpp: CTL_0 -> PP_0, CTL_1 -> PP_1).
uint32_t ppDoneBits(unsigned ctls) {return (ctls & 0xfU) << 8;}
// Wait for the transfer in flight, as sde_encoder_phys_cmd waits for pp_done before the next kickoff: the next frame
// starts as soon as the panel (90 Hz timing@1, the mode ABL leaves) took the last one. The copy itself does not wait: with one
// scanout buffer, waiting before it (gpu12-v2) serialised the 10 ms copy behind the transfer, up to 19 ms a present. 40 ms
// bounds a lost done; the gated callers sleep, never spin with interrupts off.
void dpuIdle() {
    if (!gDpu.pending) return;
    const uint64_t deadline = mach_absolute_time() + 40 * 19200;
    while ((dpuRead(kTopIntrStatus) & gDpu.pending) != gDpu.pending) {
        if (mach_absolute_time() > deadline) {
            gDpu.transferTimeouts++;
            break;
        }
        IODelay(100);
    }
    gDpu.pending = 0;
}
// The display reads the GPU's picture by itself, tiled and compressed (UBWC 4.0) as the GPU left it: the Metal plugin names the image a
// finished swap shows (native_legacy_show_picture) instead of copying it into the scanout's rows, as Android's composer hands its client
// target over on this phone. Register values: vendor sde_hw_sspp.c setup_format, setup_rects and setup_sourceaddress for ABGR8888 with
// DRM_FORMAT_MOD_QCOM_COMPRESSED (the GPU stores BGRA images in R, G, B, A order when they are tiled), sde_formats.c for the layout: the
// marks of the 16x4 tiles first, then the tiles. highest-bank-bit 3 is LPDDR5's (lahaina-sde-common.dtsi) and the GPU's (GpuPowerProbe.cpp).
struct Scan {
    bool allow, copying;                // direct pictures wanted (shell: scan); a copy for a picture of the screen is on its way
    uint64_t offered, next, now;        // physical address, 0: the scanout's rows
    uint64_t offeredBytes, begun;
    uint64_t direct, copied, errors;
    IOMemoryDescriptor *memory; uint64_t stride;   // the surface on the screen, for a copy of it
    uint32_t rows[2][9];                // the pipes as they read rows
    bool saved;
};
Scan gScan = {true};
constexpr size_t kScanPipes[2] = {0x5000, 0x7000};                 // VIG0 on CTL_0, VIG1 on CTL_1
constexpr size_t kScanRegisters[9] = {0x14, 0x1c, 0x24, 0x28, 0x30, 0x34, 0x38, 0x44, 0x48};
struct ScanLayout {uint32_t row, markRow, marks, bytes;};
ScanLayout scanLayout(uint32_t width, uint32_t height) {
    auto align = [](uint32_t value, uint32_t to) {return (value + to - 1) / to * to;};
    ScanLayout l = {align(width * 4, 256), align((width + 15) / 16, 64), 0, 0};
    l.marks = align(l.markRow * align((height + 3) / 4, 16), 4096);
    l.bytes = l.marks + align(l.row * align(height, 16), 4096);
    return l;
}
bool scanPossible() {return gScan.allow && gSpan.on && gDpu.mode == 3 && (gDpu.ctlMask & 3) == 3;}
// Between two transfers: both pipes to the next picture, latched by their CTL's flush bit at the start that follows.
void scanSelect() {
    if (gScan.next == gScan.now) return;
    if (!gScan.saved) {
        for (unsigned i = 0; i < 2; ++i)
            for (unsigned r = 0; r < 9; ++r) gScan.rows[i][r] = dpuRead(kScanPipes[i] + kScanRegisters[r]);
        gScan.saved = true;
    }
    const ScanLayout l = scanLayout(gInner.width, gInner.height);
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t *old = gScan.rows[i];
        const uint32_t tiled[9] = {(uint32_t)gScan.next + l.marks, (uint32_t)gScan.next, l.row, l.markRow, old[4] | 2U << 30, 0x03010002,
            1U << 31 | 1U, 1U << 30, 0x87 | 3U << 18};
        for (unsigned r = 0; r < 9; ++r) dpuWrite(kScanPipes[i] + kScanRegisters[r], gScan.next ? tiled[r] : old[r]);
        dpuWrite(kCtlBase + i * kBlockStride + kCtlFlush, 1U << i);
    }
    gScan.now = gScan.next;
}
// SSPP_UBWC_ERROR_STATUS: latched, cleared by its top bit (sde_hw_sspp_clear_ubwc_error).
void scanErrors() {
    if (!gScan.now || zeta_panel_asleep()) return;
    for (size_t pipe : kScanPipes) {
        const uint32_t error = dpuRead(pipe + 0x138);
        if (!error) continue;
        if (gScan.errors++ < 8) IOLog("zeta-display: pipe %#lx compressed picture %#llx error %#x\n", pipe, gScan.now, error);
        dpuWrite(pipe + 0x138, 1U << 31);
    }
}
// One frame from memory to each command-mode panel (sde trigger_start), after the previous transfer is done.
void dpuKick() {
    if (gDpu.autorefresh || !gDpu.ctlMask || zeta_panel_asleep()) return;
    dpuIdle();
    zeta_panel_between_frames();
    scanSelect();
    const uint32_t done = ppDoneBits(gDpu.ctlMask);
    dpuWrite(kTopIntrClear, done);
    for (unsigned ctl = 0; ctl < kCtls; ++ctl) {
        if (gDpu.ctlMask & (1U << ctl)) dpuWrite(kCtlBase + ctl * kBlockStride + kCtlStart, 1);
    }
    gDpu.pending = done;
    gDpu.lastStart = mach_absolute_time();
    gDpu.starts++;
    if (zeta_panel_first_frame()) {dpuIdle(); zeta_panel_show();}
}
// Every 500 ms: INTF_1 underruns and tear events, and the DSI0 status words whenever they change (first 120 logs).
void dpuHealth(bool force) {
    const uint64_t ms = mach_absolute_time() / 19200;
    const uint32_t top = dpuRead(kTopIntrStatus), intfBits = 0xffU << 24;
    if (top & intfBits) dpuWrite(kTopIntrClear, top & intfBits);
    for (unsigned intf = 1; intf <= 2; ++intf) {
        const size_t block = kIntfBase + intf * kBlockStride, tear = kTearIntr + intf * kBlockStride;
        const uint32_t status = dpuRead(block + kIntfIntrStatus), tearStatus = dpuRead(tear + 4);
        const bool underrun = top & (1U << (24 + 2 * intf));
        if (status) dpuWrite(block + kIntfIntrClear, status);
        if (tearStatus) dpuWrite(tear + 8, tearStatus);
        if (underrun) gDpu.underruns++;
        if ((force || underrun) && gDpu.healthLogs < 120) {
            gDpu.healthLogs++;
            IOLog("zeta-dpu: %llu ms intf %u top %#x intr %#x tear %#x frame %u underruns %u\n", ms, intf, top, status,
                tearStatus, dpuRead(block + kIntfFrameCount), gDpu.underruns);
        }
    }
    if (!gDpu.dsi) return;
    bool changed = force;
    uint32_t now[sizeof(kDsiRegisters) / sizeof(kDsiRegisters[0])];
    for (size_t i = 0; i < sizeof(kDsiRegisters) / sizeof(kDsiRegisters[0]); ++i) {
        now[i] = *reinterpret_cast<volatile uint32_t *>(gDpu.dsi + kDsiRegisters[i]);
        // status0 (busy bits) and the lane status move every frame; only the error words count as a change.
        if (i >= 4 && i != 5 && now[i] != gDpu.dsiLast[i]) changed = true;
        gDpu.dsiLast[i] = now[i];
    }
    if (changed && gDpu.healthLogs < 120) {
        gDpu.healthLogs++;
        IOLog("zeta-dpu: %llu ms dsi0 ver %#x ctrl %#x status %#x fifo %#x ack %#x lanes %#x phy %#x timeout %#x "
            "int %#x clk %#x\n", ms, now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7], now[8], now[9]);
    }
}
// Health every 500 ms; every 15 s for the first five minutes the scanout source and its translation too.
// zeta-snap=<n>: n pictures of the scanout for the host, the first 150 s after the hand-off and then every 30 s: every
// second pixel of every second row as RGB332, run-length coded per row (count, value), sent as hex lines
// "zsnap <id> <offset> <hex>" at 24 KiB per watch tick so the 32 KiB USB log ring never overflows.
extern "C" volatile uint64_t unixnu_dwc3_dropped __attribute__((weak_import));
struct Snap {uint8_t *data; size_t length, capacity, sent; unsigned id, taken; bool wanted;};
Snap gSnap;
void snapTake(Display &display) {
    if (!display.mapping || !display.width || !display.height) return;
    const uint32_t width = display.width / 2, height = display.height / 2;
    gSnap.capacity = (size_t)width * height * 2;
    if (!gSnap.data) gSnap.data = static_cast<uint8_t *>(IOMalloc(gSnap.capacity));
    if (!gSnap.data) return;
    auto frame = reinterpret_cast<const volatile unsigned char *>(display.mapping->getVirtualAddress());
    size_t at = 0;
    for (uint32_t y = 0; y < height; ++y) {
        auto line = reinterpret_cast<const volatile uint32_t *>(frame + (uint64_t)y * 2 * display.rowBytes);
        uint8_t value = 0, run = 0;
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t p = line[x * 2];
            const uint8_t v = (uint8_t)((((p >> 16) & 0xff) >> 5) << 5 | (((p >> 8) & 0xff) >> 5) << 2 | (p & 0xff) >> 6);
            if (run && (v != value || run == 255)) {gSnap.data[at++] = run; gSnap.data[at++] = value; run = 0;}
            value = v;
            run++;
        }
        gSnap.data[at++] = run;
        gSnap.data[at++] = value;
    }
    gSnap.length = at;
    gSnap.sent = 0;
    gSnap.id = ++gSnap.taken;
    IOLog("zsnap %u begin %u %u %lu dropped %llu\n", gSnap.id, width, height, (unsigned long)at,
        &unixnu_dwc3_dropped ? unixnu_dwc3_dropped : 0ULL);
}
void snapSend() {
    static const char kHex[] = "0123456789abcdef";
    enum : size_t {kBytes = 104};   // a log line is cut at 255 characters: with 120 the newline was lost from offset 100000 on
    char text[2 * kBytes + 1];
    for (size_t budget = 24 * 1024; gSnap.sent < gSnap.length && budget >= 2 * kBytes + 32;) {
        const size_t count = gSnap.length - gSnap.sent < kBytes ? gSnap.length - gSnap.sent : kBytes;
        for (size_t i = 0; i < count; ++i) {
            text[2 * i] = kHex[gSnap.data[gSnap.sent + i] >> 4];
            text[2 * i + 1] = kHex[gSnap.data[gSnap.sent + i] & 15];
        }
        text[2 * count] = 0;
        IOLog("zsnap %u %lu %s\n", gSnap.id, (unsigned long)gSnap.sent, text);
        gSnap.sent += count;
        budget -= 2 * count + 32;
    }
    if (gSnap.sent == gSnap.length) {
        IOLog("zsnap %u end dropped %llu\n", gSnap.id, &unixnu_dwc3_dropped ? unixnu_dwc3_dropped : 0ULL);
        gSnap.length = gSnap.sent = 0;
    }
}
void finishGpuSwap(IOService *self, int status);
// A picture of the screen is taken from the scanout's rows, which a direct picture never reaches: the plugin copies the surface on the
// screen there once, through the same offer, and the display goes on showing the image.
void scanCopy() {
    if (gScan.copying || gInner.gpuRequest || !gHandoff || !gScan.memory || !&native_gop_direct) return;
    native_gop_direct = 0;
    if (!native_gop_gpu_offer(gHandoff, gInner.object, gScan.memory, gScan.stride, gInner.width, gInner.height)) return;
    gScan.copying = true;
    gScan.begun = mach_absolute_time();
}
void dLight(OSObject *, IOTimerEventSource *);
void dpuWatchFired(OSObject *, IOTimerEventSource *timer) {
    const bool full = !(gDpu.ticks++ % 30);
    // A GPU copy that never reports (its client died with the frame: the accelerator's hand-off connection does not abandon it)
    // fails after a second, so the swap is copied on the CPU instead of holding the queue. The tick runs on the display's loop.
    for (auto &display : gDisplays) {
        if (display.gpuRequest && mach_absolute_time() - display.gpuBegun > 19200000ULL) finishGpuSwap(display.object, kIOReturnTimeout);
    }
    // Secondary clusters can still be off when the initial frequency probe runs.
    // Keep retrying here after the boot-progress monitor gives way to userspace.
    sheng_cpufreq_poll();
    dpuHealth(full);
    if (full) zeta_soc_health();
    zeta_cpufreq_thermal();
    if (full && gTiming.n) {
        // Microseconds from 19.2 MHz ticks.
        auto us = [](uint64_t ticks) {return ticks * 10 / 192;};
        const uint64_t n = gTiming.n;
        IOLog("zeta-display: present %llu swaps, copy avg %llu min %llu max %llu us, map avg %llu max %llu us, wait avg %llu "
            "max %llu us, gap avg %llu min %llu us, rows aperture %llu map %llu first fallback %lld, transfer timeouts %u\n", n,
            us(gTiming.copy / n), us(gTiming.copyMin), us(gTiming.copyMax), us(gTiming.map / n), us(gTiming.mapMax),
            us(gTiming.wait / n), us(gTiming.waitMax), gTiming.gaps ? us(gTiming.gap / gTiming.gaps) : 0, us(gTiming.gapMin),
            gTiming.apertureRows, gTiming.mapRows, gTiming.fallbackRow ? (long long)gTiming.fallbackRow - 1 : -1LL,
            gDpu.transferTimeouts);
        const uint64_t last = gTiming.last;
        gTiming = {};
        gTiming.last = last;
    }
    if (full && gGpu.offers) {
        auto us = [](uint64_t ticks) {return ticks * 10 / 192;};
        IOLog("zeta-display: gpu present %llu offers, %llu done, %llu failed (last %#x), copy avg %llu max %llu us, gap avg %llu "
            "min %llu us\n", gGpu.offers, gGpu.done, gGpu.failed, gGpu.lastStatus, gGpu.done ? us(gGpu.copy / gGpu.done) : 0,
            us(gGpu.copyMax), gGpu.gaps ? us(gGpu.gap / gGpu.gaps) : 0, us(gGpu.gapMin));
        const uint64_t last = gGpu.last;
        gGpu = {};
        gGpu.last = last;
    }
    if (full && gDpu.watched < 20) {
        char when[16];
        snprintf(when, sizeof(when), "watch %u", gDpu.watched++);
        dpuDump(when);
        scanoutSample(when, gDisplays[0]);
    }
    scanErrors();
    if (gScan.copying && mach_absolute_time() - gScan.begun > 19200000ULL) gScan.copying = false;
    if (gSnap.length) snapSend();
    else if (gSnap.wanted && gScan.now) scanCopy();
    else if (gSnap.wanted) {gSnap.wanted = false; snapTake(gInner);}
    else if (gSnap.taken < bootArg("zeta-snap") && gDpu.ticks >= 300 && !((gDpu.ticks - 300) % 60)) snapTake(gDisplays[0]);
    // The refresh frame, only when no present sent one in the last 400 ms (presents run on this work loop).
    if (gDpu.mode == 3 && mach_absolute_time() - gDpu.lastStart > 400 * 19200) dpuKick();
    if (gDpu.ticks < 2400 || gDpu.mode == 3) timer->setTimeoutMS(500);
}
// Per present, unless autorefresh sends the frames.
void dpuStart() {
    if (gDpu.mode >= 2) dpuKick();
}
void dpuHandoff() {
    gDpu.mode = bootArg("zeta-dpu");
    if (gDpu.base || !gDpu.mode) return;
    gDpu.memory = IOMemoryDescriptor::withPhysicalAddress(kMdpPhysical, kMdpLength, kIODirectionInOut);
    gDpu.map = gDpu.memory ? gDpu.memory->map(kIOMapInhibitCache) : nullptr;
    if (!gDpu.map || !gDpu.map->getVirtualAddress()) {
        IOLog("zeta-dpu: MDP map failed\n");
        OSSafeReleaseNULL(gDpu.map);
        OSSafeReleaseNULL(gDpu.memory);
        return;
    }
    gDpu.base = reinterpret_cast<volatile unsigned char *>(gDpu.map->getVirtualAddress());
    gDpu.smmuMemory = IOMemoryDescriptor::withPhysicalAddress(kSmmuPhysical, kSmmuLength, kIODirectionInOut);
    gDpu.smmuMap = gDpu.smmuMemory ? gDpu.smmuMemory->map(kIOMapInhibitCache) : nullptr;
    if (gDpu.smmuMap) gDpu.smmu = reinterpret_cast<volatile unsigned char *>(gDpu.smmuMap->getVirtualAddress());
    // DSI0 carries INTF_1, so its AHB and byte clocks run while the panel shows the firmware frame.
    gDpu.dsiMemory = IOMemoryDescriptor::withPhysicalAddress(kDsi0Physical, kDsiLength, kIODirectionInOut);
    gDpu.dsiMap = gDpu.dsiMemory ? gDpu.dsiMemory->map(kIOMapInhibitCache) : nullptr;
    if (gDpu.dsiMap) gDpu.dsi = reinterpret_cast<volatile unsigned char *>(gDpu.dsiMap->getVirtualAddress());
    dpuDump("hand-off");
    zeta_dsi_survey(gDpu.base);
    // Spanned: both source pipes on the wide frame (SSPP_SRC_YSTRIDE0 0x24, SSPP_SRC_XY 0x08), VIG1 cropped to the
    // right panel's columns, each latched by its CTL's pipe flush bit (VIG0 bit 0 on CTL_0, VIG1 bit 1 on CTL_1).
    if (gSpan.on) {
        const uint32_t vig0 = 0x5000, vig1 = 0x7000;
        dpuWrite(vig0 + kPipeStride, gSpan.rowBytes);
        dpuWrite(vig0 + 0x08, 0);
        dpuWrite(kCtlBase + kCtlFlush, 1U << 0);
        const bool second = dpuRead(kCtlBase + kBlockStride + kCtlIntfActive) & 4;
        if (second) {
            dpuWrite(vig1 + kPipeStride, gSpan.rowBytes);
            dpuWrite(vig1 + 0x08, gSpan.panel + gSpan.hinge);
            dpuWrite(kCtlBase + kBlockStride + kCtlFlush, 1U << 1);
        }
        IOLog("zeta-dpu: spanned %u + %u + %u, row %u, second panel %d: vig0 xy %#x stride %#x vig1 xy %#x stride %#x\n",
            gSpan.panel, gSpan.hinge, gSpan.panel, gSpan.rowBytes, second, dpuRead(vig0 + 0x08),
            dpuRead(vig0 + kPipeStride), dpuRead(vig1 + 0x08), dpuRead(vig1 + kPipeStride));
    }
    dpuHealth(true);
    for (unsigned ctl = 0; ctl < kCtls; ++ctl) {
        const uint32_t active = dpuRead(kCtlBase + ctl * kBlockStride + kCtlIntfActive) & kDsiInterfaces;
        if (active) {
            gDpu.ctlMask |= 1U << ctl;
            gDpu.intfMask |= active;
        }
    }
    if (gDpu.mode < 2 || !gDpu.ctlMask) {
        IOLog("zeta-dpu: mode %u ctls %#x intfs %#x, not driving\n", gDpu.mode, gDpu.ctlMask, gDpu.intfMask);
        return;
    }
    // Lahaina catalog QoS for a real-time linear pipe at 60 Hz (lahaina-sde-common.dtsi danger/safe/qos-lut-linear
    // index 0), danger/safe signalling on (sde_hw_sspp_setup_qos_ctrl; vblank QoS is for video mode only).
    if (bootArg("zeta-qos") == 1) {
        for (size_t pipe : kPipes) {
            if (!dpuRead(pipe + kPipeAddress)) continue;
            dpuWrite(pipe + 0x60, 0x0000ffff);
            dpuWrite(pipe + 0x64, 0x0000fff0);
            dpuWrite(pipe + 0x74, 0x44556677);
            dpuWrite(pipe + 0x78, 0x00112233);
            dpuWrite(pipe + 0x6c, (dpuRead(pipe + 0x6c) & ~(1U << 16)) | 1U);
            IOLog("zeta-dpu: pipe %#lx qos programmed\n", pipe);
        }
    }
    // sde setup_autorefresh: BIT(31) | frame count (1 = every tear-check pass), only where tear check runs.
    bool refreshing = true;
    for (unsigned intf = 1; intf <= 2; ++intf) {
        if (!(gDpu.intfMask & (1U << intf))) continue;
        const size_t block = kIntfBase + intf * kBlockStride;
        if (!(dpuRead(block + kIntfTearCheck) & 1)) {
            refreshing = false;
            continue;
        }
        if (gDpu.mode == 3) {
            dpuWrite(block + kIntfAutorefresh, 0);
            refreshing = false;
            continue;
        }
        if (!(dpuRead(block + kIntfAutorefresh) & kAutorefreshEnable)) dpuWrite(block + kIntfAutorefresh, kAutorefreshEnable | 1);
    }
    // Autorefresh off: let the frame in flight finish before the first kick.
    if (gDpu.mode == 3) IOSleep(40);
    gDpu.autorefresh = refreshing;
    dpuKick();
    IOSleep(50);
    dpuDump("driven");
    IOLog("zeta-dpu: ctls %#x intfs %#x autorefresh %d\n", gDpu.ctlMask, gDpu.intfMask, gDpu.autorefresh);
}

// The first few swaps the backend holds without presenting name the gate that held them.
void stall(Display *display, const void *request, const char *gate) {
    if (display->stalls >= 8) return;
    display->stalls++;
    IOLog("zeta-display: swap %u held (%s)\n", request ? field<uint32_t>(request, kRequestSwapID) : 0, gate);
}

// The present copy runs near 170 MB/s. AT S1E1R gives a mapping's memory attribute (PAR_EL1.ATTR: 0xff write-back,
// 0x44 non-cacheable, 0x00/0x04 device); XNU keeps a page's own attribute (VM_WIMG: 2 copyback, 6 write-combined, 7 io).
extern "C" unsigned int pmap_cache_attributes(unsigned int pn);
extern "C" uint64_t kvtophys(vm_offset_t va);
extern "C" uint64_t phystokv(uint64_t pa);
extern "C" unsigned long gPhysBase, real_phys_size;
extern "C" boolean_t ml_set_interrupts_enabled(boolean_t enable);
uint64_t memoryAttribute(uintptr_t va) {
    const boolean_t enabled = ml_set_interrupts_enabled(false);
    uint64_t par;
    __asm__ volatile ("at s1e1r, %1\n isb\n mrs %0, par_el1" : "=r"(par) : "r"(va));
    ml_set_interrupts_enabled(enabled);
    return par & 1 ? ~0ULL : par >> 56;
}
// zeta-copy=1: read the surface through the kernel's cacheable physical aperture, page by page from the surface map's
// translations. A page the client maps non-cacheable reaches DRAM past the caches, so its aperture lines are cleaned and
// invalidated first; a copyback page is coherent with the client's cache as it is.
bool apertureRead(unsigned char *to, const unsigned char *from, size_t bytes, bool invalidate) {
    while (bytes) {
        const size_t left = PAGE_SIZE - (uintptr_t(from) & PAGE_MASK), chunk = bytes < left ? bytes : left;
        uint64_t pa = kvtophys(vm_offset_t(from));
        // The surface map is entered on first touch (copyprobe-v1: only the rows the probe had read translated): one read
        // through it faults the page in.
        if (!pa) {
            (void)*reinterpret_cast<const volatile unsigned char *>(from);
            pa = kvtophys(vm_offset_t(from));
        }
        if (!pa || pa < gPhysBase || pa - gPhysBase >= real_phys_size) return false;
        const auto aperture = reinterpret_cast<const unsigned char *>(phystokv(pa));
        if (invalidate) {
            for (uintptr_t at = uintptr_t(aperture) & ~uintptr_t(63); at < uintptr_t(aperture) + chunk; at += 64)
                __asm__ volatile ("dc civac, %0" :: "r"(at) : "memory");
            __asm__ volatile ("dsb sy" ::: "memory");
        }
        memcpy(to, aperture, chunk);
        to += chunk;
        from += chunk;
        bytes -= chunk;
    }
    return true;
}
// Every 60th present: 64 rows read from the surface map into a cached line, the same rows read through the aperture,
// and the line written to the scanout (the copy that follows writes those rows again), with each side's attributes.
void copyProbe(const unsigned char *from, uint64_t stride, unsigned char *to, uint32_t rowBytes, uint32_t width) {
    const size_t bytes = size_t(width) * 4;
    auto line = static_cast<unsigned char *>(IOMallocData(bytes));
    if (!line) return;
    uint64_t read = 0, write = 0;
    for (uint32_t row = 0; row < 64; ++row) {
        const uint64_t start = mach_absolute_time();
        memcpy(line, from + row * stride, bytes);
        const uint64_t middle = mach_absolute_time();
        memcpy(to + uint64_t(row) * rowBytes, line, bytes);
        __asm__ volatile ("dsb sy" ::: "memory");
        write += mach_absolute_time() - middle;
        read += middle - start;
    }
    const uint64_t pa = kvtophys(vm_offset_t(from));
    const unsigned wimg = pa ? pmap_cache_attributes(unsigned(pa >> PAGE_SHIFT)) : 0;
    const uint64_t start = mach_absolute_time();
    bool ok = true;
    for (uint32_t row = 0; row < 64 && ok; ++row) ok = apertureRead(line, from + row * stride, bytes, wimg != 2);
    const uint64_t aperture = mach_absolute_time() - start;
    IOLog("zeta-display: copy probe 64 rows of %zu bytes: surface read %llu us, scanout write %llu us, aperture read %llu us%s; "
        "attr surface %#llx aperture %#llx scanout %#llx, surface page %#llx wimg %#x\n", bytes, read * 10 / 192, write * 10 / 192,
        aperture * 10 / 192, ok ? "" : " (failed)", memoryAttribute(uintptr_t(from)),
        pa ? memoryAttribute(uintptr_t(phystokv(pa))) : ~0ULL, memoryAttribute(uintptr_t(to)), pa, wimg);
    IOFreeData(line, bytes);
}

// Retire the swap after the copy and its store barrier: memory scanout completion, not a vblank or a fence.
void finishTransfer(IOService *self, Display *display, const void *request) {
    if (bootArg("offline-legacy-retire") != 1 && bootArg("offline-legacy-cpu-present") != 1) return;
    if (!activateOnlyPendingSwap(self, request)) return stall(display, request, "not the ready head");
    removeValidated(display, request);
    original<void (*)(IOService *)>(kSwapComplete)(self);
    display->transferred = false;
    kick(self);
}

void kickOnce(IOService *self, Display *display) {
    const void *request = field<const void *>(self, kReadyHead);
    if (bootArg("offline-legacy-transfer") != 1 || display->transferred || !display->logicalPM || !display->mapping ||
        !display->primary) {
        if (request) stall(display, request, display->transferred ? "transfer in flight" : "display not ready");
        return;
    }
    if (!request) return;
    if (!isValidated(display, request)) return stall(display, request, "not validated");
    if (display == &gInner && gScan.copying) return;            // kicked again when the copy is done
    if (display == &gOuter) {
        display->transferred = true;
        if (display->presented++ < 2) IOLog("zeta-display: outer screen picture %u\n", display->presented);
        return finishTransfer(self, display, request);
    }
    OSObject *surface = field<OSObject *>(request, kRequestSurfaces);
    auto destination = reinterpret_cast<unsigned char *>(display->mapping->getVirtualAddress());
    const uint32_t width = display->width, height = display->height;
    if (!surface) {
        // A validated blank swap (every layer disabled over black): fill the scanout.
        if (!prepareScanout()) return;
        for (uint32_t row = 0; row < height; ++row) {
            auto line = reinterpret_cast<volatile uint32_t *>(destination + (uint64_t)row * display->rowBytes);
            for (uint32_t x = 0; x < width; ++x) line[x] = 0xff000000U;
        }
        __asm__ volatile ("dsb sy" ::: "memory");
        gScan.next = 0;
        dpuStart();
        display->transferred = true;
        finishTransfer(self, display, request);
        return;
    }
    const uint64_t begun = mach_absolute_time();
    IOMemoryDescriptor *memory = gBind.memory(surface);
    const uint64_t stride = gBind.rowBytes(surface), allocation = gBind.allocSize(surface);
    if (!memory || !surfaceBounds(width, height, stride, allocation, memory->getLength()))
        return stall(display, request, "surface bounds");
    // sheng-fb-gpu=1 (sheng's kickOnce): the frame is offered to the Metal plugin's GPU copy into the scanout (UniXNU
    // NativeMetal GpuScanoutClient.h) instead of being copied here; the swap retires when the copy is reported
    // (native_legacy_gpu_complete). A refused offer, or a failed copy, takes the CPU copy below for that swap.
    if (gHandoff && !display->gpuBypass && bootArg("zeta-opaque") != 1) {
        if (!prepareScanout()) return stall(display, request, "scanout busy");
        if (&native_gop_direct) native_gop_direct = scanPossible();
        if (native_gop_gpu_offer(gHandoff, self, memory, stride, width, height)) {
            gGpu.offers++;
            if (gGpu.last && (!gGpu.gapMin || begun - gGpu.last < gGpu.gapMin)) gGpu.gapMin = begun - gGpu.last;
            if (gGpu.last) {
                gGpu.gap += begun - gGpu.last;
                gGpu.gaps++;
            }
            gGpu.last = begun;
            display->gpuRequest = request;
            display->gpuBegun = begun;
            kernel_debug(kTraceHandedOver, field<uint32_t>(request, kRequestSwapID), begun, 0, 0, 0);
            display->transferred = true;
            return;
        }
    }
    // zeta-surface-flush=1: clean and invalidate the surface's lines before the copy and log swaps whose cached reads
    // were stale (none were found on the spanned Setup screen; its bands were the boot-progress banner, see spanVideo).
    IOMemoryMap *source = memory->map(kIOMapAnywhere | kIOMapReadOnly);
    if (!source || !source->getVirtualAddress() || source->getLength() < allocation) {
        OSSafeReleaseNULL(source);
        return stall(display, request, "surface map");
    }
    if (bootArg("zeta-surface-flush") == 1) {
        // Every 16th row summed through the cache before and after the flush: a difference is a stale line.
        auto rows = [&] {
            uint64_t sum = 0;
            for (uint32_t row = 0; row < height; row += 16) {
                auto line = reinterpret_cast<const volatile uint64_t *>(source->getVirtualAddress() + row * stride);
                for (uint32_t x = 0; x < width / 2; ++x) sum = sum * 31 + line[x];
            }
            return sum;
        };
        const uint64_t before = rows();
        memory->performOperation(kIOMemoryIncoherentIOFlush, 0, allocation);
        const uint64_t after = rows();
        static unsigned staleFrames, staleLogs;
        if (before != after && staleLogs < 20) {
            staleLogs++;
            IOLog("zeta-display: swap %u read stale cache lines (%u stale of %u frames)\n",
                field<uint32_t>(request, kRequestSwapID), ++staleFrames, display->presented + 1);
        } else if (before != after) ++staleFrames;
    }
    const uint64_t mapped = mach_absolute_time();
    if (!prepareScanout()) {
        OSSafeReleaseNULL(source);
        return stall(display, request, "scanout busy");
    }
    const uint64_t ready = mach_absolute_time();
    auto from = reinterpret_cast<const unsigned char *>(source->getVirtualAddress());
    // zeta-opaque=1: the source pipe blends with the alpha byte (SSPP format alpha enable), so a render-server frame
    // with transparent black would not reach the panel as black; the scanout is the top layer and takes it opaque.
    const bool opaque = bootArg("zeta-opaque") == 1;
    if (display->presented % 60 == 1) copyProbe(from, stride, destination, display->rowBytes, width);
    bool aperture = !opaque && bootArg("zeta-copy") == 1;
    const uint64_t page = aperture ? kvtophys(vm_offset_t(from)) : 0;
    const bool invalidate = !page || pmap_cache_attributes(unsigned(page >> PAGE_SHIFT)) != 2;
    for (uint32_t row = 0; row < height; ++row) {
        if (aperture) {
            aperture = apertureRead(destination + (uint64_t)row * display->rowBytes, from + row * stride, (size_t)width * 4,
                invalidate);
            if (aperture) {
                gTiming.apertureRows++;
                continue;
            }
            if (!gTiming.fallbackRow || row + 1 < gTiming.fallbackRow) gTiming.fallbackRow = row + 1;
        }
        gTiming.mapRows++;
        if (!opaque) {
            memcpy(destination + (uint64_t)row * display->rowBytes, from + row * stride, (size_t)width * 4);
            continue;
        }
        auto in = reinterpret_cast<const uint64_t *>(from + row * stride);
        auto out = reinterpret_cast<uint64_t *>(destination + (uint64_t)row * display->rowBytes);
        for (uint32_t x = 0; x < width / 2; ++x) out[x] = in[x] | 0xff000000ff000000ULL;
    }
    __asm__ volatile ("dsb sy" ::: "memory");
    const uint64_t copied = mach_absolute_time();
    OSSafeReleaseNULL(source);
    // The map figure includes the unmap.
    timingAdd(gTiming.map, gTiming.mapMax, mapped - begun + mach_absolute_time() - copied);
    timingAdd(gTiming.wait, gTiming.waitMax, ready - mapped);
    timingAdd(gTiming.copy, gTiming.copyMax, copied - ready);
    if (!gTiming.copyMin || copied - ready < gTiming.copyMin) gTiming.copyMin = copied - ready;
    if (gTiming.last && (!gTiming.gapMin || begun - gTiming.last < gTiming.gapMin)) gTiming.gapMin = begun - gTiming.last;
    if (gTiming.last) {
        gTiming.gap += begun - gTiming.last;
        gTiming.gaps++;
    }
    gTiming.last = begun;
    gTiming.n++;
    gScan.next = 0;
    dpuStart();
    frameShown(field<uint32_t>(request, kRequestSwapID), begun);
    display->transferred = true;
    if (display->presented < 4 || display->presented % 600 == 0) {
        IOLog("zeta-display: presented swap %u (%ux%u, stride %llu), %u frames, %u starts\n",
            field<uint32_t>(request, kRequestSwapID), width, height, stride, display->presented + 1, gDpu.starts);
        if (display->presented < 2) dpuDump("present");
        dpuHealth(true);
        scanoutSample("present", *display);
        IOLog("zeta-display: swap %u surface format %#x planes %u alloc %llu\n", field<uint32_t>(request, kRequestSwapID),
            gBind.format(surface), gBind.planes(surface), allocation);
    }
    display->presented++;
    finishTransfer(self, display, request);
}

// swap_begin_gated (sheng's kickSwapQueue): a retirement inside a kick only asks the running kick to loop.
void kick(IOService *self) {
    Display *display = displayFor(self);
    if (!display) return;
    if (display->kicking) {display->rekick = true; return;}
    display->kicking = true;
    do {
        display->rekick = false;
        kickOnce(self, display);
        display->gpuBypass = false;
    } while (display->rekick && !display->transferred);
    display->kicking = false;
}

// The GPU client reported its copy (status 0) or lost it, on the display's work loop (sheng's finishGpuSwap). A finished
// copy is scanned and retires the swap like the CPU copy; anything else copies the same swap on the CPU.
void finishGpuSwap(IOService *self, int status) {
    Display *display = displayFor(self);
    if (display == &gInner && gScan.copying) {
        gScan.copying = false;
        if (!status && gSnap.wanted) {gSnap.wanted = false; snapTake(gInner);}
        kick(self);
        return;
    }
    const void *request = display ? display->gpuRequest : nullptr;
    if (!request) return;
    display->gpuRequest = nullptr;
    if (status) {
        gGpu.failed++;
        gGpu.lastStatus = status;
        display->transferred = false;
        display->gpuBypass = true;
        kick(self);
        return;
    }
    gGpu.done++;
    timingAdd(gGpu.copy, gGpu.copyMax, mach_absolute_time() - display->gpuBegun);
    gScan.next = gScan.offeredBytes >= scanLayout(display->width, display->height).bytes ? gScan.offered : 0;
    gScan.offered = 0;
    if (gScan.next) gScan.direct++; else gScan.copied++;
    if (OSObject *surface = field<OSObject *>(request, kRequestSurfaces)) {
        IOMemoryDescriptor *shown = gBind.memory(surface);
        if (shown != gScan.memory) {
            if (shown) shown->retain();
            OSSafeReleaseNULL(gScan.memory);
            gScan.memory = shown;
        }
        gScan.stride = gBind.rowBytes(surface);
    }
    dpuStart();
    frameShown(field<uint32_t>(request, kRequestSwapID), display->gpuBegun);
    if (display->presented < 4 || display->presented % 600 == 0)
        IOLog("zeta-display: GPU presented swap %u, %u frames\n", field<uint32_t>(request, kRequestSwapID), display->presented + 1);
    display->presented++;
    finishTransfer(self, display, request);
}

// Display refresh tick, ported from UniXNU NativeLegacyDisplay (boot-arg sheng-vsync=<Hz>). Only the platform subclass
// calls the family's vsync sender from the panel's vblank, and that subclass is not part of this port: without the tick
// the render server never sees a vsync. It runs on the family's work loop, the loop of the command gate that adds and
// removes the vsync clients, while at least one client is registered.
bool vsyncWanted(IOService *self) {return field<const void *>(self, kVsyncClients) != nullptr;}
void armVsync(IOService *self, Display *display) {
    if (!display->vsyncTimer || display->vsyncArmed || !vsyncWanted(self)) return;
    display->vsyncArmed = true;
    display->vsyncNext = mach_absolute_time() + display->vsyncInterval;
    display->vsyncTimer->wakeAtTime(display->vsyncNext);
}
// How much sooner the next tick should come, to fall together with the panel's own refresh: the tear check counts lines from
// vdisplay (1892) on since the panel's last signal (INTF_1 +0x298, low half), one every so many 19.2 MHz ticks (+0x288). Two clocks that
// run past each other show a picture twice, or two within one refresh, every few seconds. A quarter of the way each time.
int64_t vsyncLate(const Display *display) {
    if (!gDpu.ctlMask || zeta_panel_asleep() || zeta_panel_hz(0) != display->vsyncHz) return 0;
    const size_t block = kIntfBase + kBlockStride;
    const int64_t line = dpuRead(block + 0x298) & 0xffff, tick = dpuRead(block + 0x288) & 0x7ffff, period = (int64_t)display->vsyncInterval;
    int64_t late = (line - 1892) * tick;
    if (late < 0 || late > period + period / 4) return 0;       // no signal: the panels are starting or off
    if (late > period / 2) late -= period;
    return late / 4;
}
void vsyncFired(OSObject *owner, IOTimerEventSource *) {
    IOService *self = static_cast<IOService *>(owner);
    Display *display = displayFor(self);
    if (!display) return;
    display->vsyncArmed = false;
    if (!display->vsyncTimer || !vsyncWanted(self)) return;
    const uint64_t now = mach_absolute_time();
    kernel_debug(kTraceRefresh, now, 0, 0, 0, 0);
    gBind.vsyncNotify(self, now, mach_continuous_time(), display->vsyncInterval);
    if (display->vsyncSent++ == 0) IOLog("zeta-display: first vsync at %u Hz\n", display->vsyncHz);
    display->vsyncNext += display->vsyncInterval - vsyncLate(display);
    if (display->vsyncNext <= now) display->vsyncNext = now + display->vsyncInterval;
    display->vsyncArmed = true;
    display->vsyncTimer->wakeAtTime(display->vsyncNext);
}
void startVsync(IOService *self, Display *display) {
    const unsigned hz = bootArg("sheng-vsync");
    if (!hz || hz > 240 || !display->primary || !display->mapping || display->vsyncTimer) return;
    IOWorkLoop *loop = self->getWorkLoop();
    IOTimerEventSource *timer = loop ? IOTimerEventSource::timerEventSource(self, &vsyncFired) : nullptr;
    if (!timer || loop->addEventSource(timer) != kIOReturnSuccess) {
        OSSafeReleaseNULL(timer);
        IOLog("zeta-display: vsync timer unavailable\n");
        return;
    }
    nanoseconds_to_absolutetime(1000000000ULL / hz, &display->vsyncInterval);
    display->vsyncHz = hz;
    display->vsyncTimer = timer;
    loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
        IOService *service = static_cast<IOService *>(owner);
        if (Display *entry = displayFor(service)) armVsync(service, entry);
        return kIOReturnSuccess;
    }, self);
    IOLog("zeta-display: vsync tick %u Hz\n", hz);
}
void stopVsync(IOService *self, Display *display) {
    if (!display->vsyncTimer) return;
    display->vsyncTimer->cancelTimeout();
    if (IOWorkLoop *loop = self->getWorkLoop()) loop->removeEventSource(display->vsyncTimer);
    OSSafeReleaseNULL(display->vsyncTimer);
    display->vsyncArmed = false;
}

// Overrides, in the slots of the vtable copy. The first argument is the object, as in a member function.
void dFree(IOService *self) {
    if (Display *display = displayFor(self)) {
        stopVsync(self, display);
        if (display->logicalPM) self->PMstop();
        OSSafeReleaseNULL(display->mapping);
        *display = {};
    }
    original<void (*)(IOService *)>(kFree)(self);
}
void dStop(IOService *self, IOService *provider) {
    Display *display = displayFor(self);
    if (display) {
        stopVsync(self, display);
        display->transferred = false;
        display->gpuRequest = nullptr;
        for (auto &entry : display->validated) entry = nullptr;
        if (display->logicalPM) {self->PMstop(); display->logicalPM = false;}
        display->primary = false;
    }
    original<void (*)(IOService *, IOService *)>(kStop)(self, provider);
    if (display) OSSafeReleaseNULL(display->mapping);
}
void reallyPowered(IOService *self, bool on) {
    setField<uint32_t>(self, kControllerPowered, on);
    setField<uint32_t>(self, kPanelPowered, on);
}
bool dStart(IOService *self, IOService *provider) {
    Display *display = displayFor(self);
    if (!display || !original<bool (*)(IOService *, IOService *)>(kStart)(self, provider)) return false;
    if (display->primary && display->mapping) announcePoweredByFirmware(self);
    setField<uint8_t>(self, kSwitchesPower, 1);     // dPowerAction does it
    reallyPowered(self, true);                      // the firmware left both panels on
    if (bootArg("offline-legacy-pm") != 1) return true;
    if (bootArg("offline-legacy-phase") != 4 || !display->mapping || !display->primary) {
        original<void (*)(IOService *, IOService *)>(kStop)(self, provider);
        return false;
    }
    // IOKit PM for logical scanout scheduling only: GOP has no panel power switch.
    static IOPMPowerState states[2];
    states[0].version = states[1].version = 1;
    states[1].capabilityFlags = kIOPMDeviceUsable;
    self->PMinit();
    provider->joinPMtree(self);
    IOReturn status = self->registerPowerDriver(self, states, 2);
    display->logicalPM = status == kIOReturnSuccess;
    if (display->logicalPM) status = self->changePowerStateToPriv(1);
    IOLog("zeta-display: power driver %#x\n", status);
    if (status != kIOReturnSuccess) {
        self->PMstop();
        display->logicalPM = false;
        original<void (*)(IOService *, IOService *)>(kStop)(self, provider);
        return false;
    }
    startVsync(self, display);
    if (display->primary && gDpu.base && !gDpu.watch) {
        IOWorkLoop *loop = self->getWorkLoop();
        gDpu.watch = loop ? IOTimerEventSource::timerEventSource(self, &dpuWatchFired) : nullptr;
        if (gDpu.watch && loop->addEventSource(gDpu.watch) == kIOReturnSuccess) gDpu.watch->setTimeoutMS(500);
        else OSSafeReleaseNULL(gDpu.watch);
        gDpu.light = loop ? IOTimerEventSource::timerEventSource(self, &dLight) : nullptr;
        if (gDpu.light && loop->addEventSource(gDpu.light) != kIOReturnSuccess) OSSafeReleaseNULL(gDpu.light);
    }
    return true;
}
// sheng's native_legacy_client_enter/observed: which process opens the framebuffer, and the result.
IOReturn dNewUserClient(IOService *self, task_t task, void *security, UInt32 type, IOUserClient **client) {
    IOReturn status = original<IOReturn (*)(IOService *, task_t, void *, UInt32, IOUserClient **)>(kNewUserClient)(
        self, task, security, type, client);
    char name[32] = "?";
    proc_name(proc_selfpid(), name, sizeof(name));
    IOLog("zeta-display: user client type %u for %s[%d] -> %#x %s\n", (unsigned)type, name, proc_selfpid(), status,
        status == kIOReturnSuccess && client && *client ? (*client)->getMetaClass()->getClassName() : "-");
    // The compositor's next step is the IOSurface root (iOS IOCoreSurfaceRoot, aliased to the KDK IOSurfaceRoot).
    OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
    IOService *root = matching ? IOService::copyMatchingService(matching) : nullptr;
    const OSSymbol *rootClass = OSSymbol::withCStringNoCopy("IOSurfaceRoot");
    const OSMetaClass *meta = rootClass ? OSMetaClass::copyMetaClassWithName(rootClass) : nullptr;
    OSSafeReleaseNULL(rootClass);
    IOLog("zeta-display: IOSurfaceRoot service %d instances %u\n", root != nullptr, meta ? meta->getInstanceCount() : 0);
    if (meta) meta->releaseMetaClass();
    OSSafeReleaseNULL(root);
    OSSafeReleaseNULL(matching);
    return status;
}
IOReturn dSetPowerState(IOService *self, unsigned long ordinal, IOService *device) {
    Display *display = displayFor(self);
    if (display && display->logicalPM && (ordinal > 1 || !display->mapping)) return kIOReturnUnsupported;
    return original<IOReturn (*)(IOService *, unsigned long, IOService *)>(kSetPowerState)(self, ordinal, device);
}
// Every request for a display state comes through here, on the work loop. "requested" is IOKit's power management (setPowerState with
// a device); "powered" is iOS's own, IOMobileFramebufferRequestPowerChange, when the phone locks and wakes (set_power_state_gated).
// The main display is both panels; the cover is the same glass and has nothing of its own to switch.
int dPowerAction(IOService *self, StateRequest *request, bool wait) {
    Display *display = displayFor(self);
    const bool names = request && !request->skipPowered, on = names && request->powered;
    if (names) IOLog("zeta-display: iOS turns the %s display %s (%u)\n", display && display != &gOuter ? "main" : "cover", on ? "on" : "off",
                     request->powered);
    if (names && display && display != &gOuter && display->mapping && gDpu.base && gDpu.mode == 3) {
        if (!on) dpuIdle();
        zeta_panel_power(on);
        if (on && gDpu.light) gDpu.light->setTimeoutMS(300);   // where no new picture comes, the last one is shown
    }
    if (names && display) reallyPowered(self, on);
    return original<int (*)(IOService *, StateRequest *, bool)>(kPowerAction)(self, request, wait);
}
// iOS sets the brightness here: IOMFBBrightnessLevel, nits in 16.16, on the main display for both panels. It goes out with the
// next frame; where no picture is on its way, the light timer sends the present one again.
IOReturn dSetProperties(IOService *self, OSObject *properties) {
    OSDictionary *wanted = OSDynamicCast(OSDictionary, properties);
    OSNumber *level = wanted ? OSDynamicCast(OSNumber, wanted->getObject("IOMFBBrightnessLevel")) : nullptr;
    if (!level) return original<IOReturn (*)(IOService *, OSObject *)>(kSetProperties)(self, properties);
    static unsigned said;
    if (said < 20) {
        said++;
        IOLog("zeta-display: %s sets %u.%02u nits\n", self->getName(), level->unsigned32BitValue() >> 16,
            (level->unsigned32BitValue() & 0xffff) * 100 >> 16);
    }
    zeta_panel_nits(level->unsigned32BitValue());
    self->setProperty("IOMFBBrightnessLevel", level);
    if (gDpu.light && zeta_panel_waiting()) gDpu.light->setTimeoutMS(12);
    return kIOReturnSuccess;
}
void dLight(OSObject *, IOTimerEventSource *) {
    if (gDpu.mode == 3 && zeta_panel_waiting()) dpuKick();
}
void dRegisterService(IOService *self, IOOptionBits options) {
    if (bootArg("offline-legacy-register") != 1) {
        panic("zeta-display: registerService without offline-legacy-register (caller %p)", __builtin_return_address(0));
    }
    self->IOService::registerService(options);
    IOLog("zeta-display: registered %s\n", self->getName());
}
bool dIsMainDisplay(IOService *self) {
    Display *display = displayFor(self);
    return display && display->primary;
}
// The original assumes an AppleARMIODevice provider; the GOP nub has no dot pitch unless the tree names one.
IOReturn dGetDotPitch(IOService *self, uint32_t *pitch) {
    if (!pitch) return kIOReturnBadArgument;
    *pitch = 0;
    IOService *provider = self->getProvider();
    if (!provider) return kIOReturnNotReady;
    OSData *data = OSDynamicCast(OSData, provider->getProperty("dot-pitch"));
    if (!data) return kIOReturnNotFound;
    if (data->getLength() != sizeof(*pitch)) return kIOReturnBadArgument;
    memcpy(pitch, data->getBytesNoCopy(), sizeof(*pitch));
    return kIOReturnSuccess;
}

// The UI scale (offline-legacy-unit-scale=1..3): logical points = scanout pixels / scale, published in /chosen.
bool publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value) {
    if (OSObject *previous = entry->getProperty(key)) {
        OSData *data = OSDynamicCast(OSData, previous);
        uint32_t word = 0;
        if (!data || data->getLength() != sizeof(word)) return false;
        memcpy(&word, data->getBytesNoCopy(), sizeof(word));
        return word == value;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    bool result = data && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    return result;
}
bool unitScalePolicy(const PE_Video &video) {
    unsigned scale = bootArg("offline-legacy-unit-scale");
    if (!scale) return true;
    if (scale > 3 || bootArg("offline-legacy-phase") != 4) return false;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    bool result = chosen && publishOrMatchWord(chosen, "display-scale", scale) &&
        publishOrMatchWord(chosen, "display-rotation", video.v_rotate);
    OSSafeReleaseNULL(chosen);
    return result;
}

bool dStartHardware(IOService *self) {
    Display *display = displayFor(self);
    if (!display || bootArg("offline-legacy-gop") != 1) return false;
    self->setProperty("IOMFBUUID", display == &gOuter ? kOuterUUID : kInnerUUID);
    self->setProperty("primary", display == &gOuter ? 0 : 1, 32);
    // The shortest time between two pictures, in 1/2^32 s: QuartzCore takes 60 Hz where a display does not say. The panels run
    // at 90 Hz (DsiPanel.cpp panelRate), and sheng-vsync carries that rate.
    if (display != &gOuter) {
        const unsigned hz = bootArg("sheng-vsync");
        OSDictionary *refresh = hz ? OSDictionary::withCapacity(1) : nullptr;
        OSNumber *interval = hz ? OSNumber::withNumber((1ULL << 32) / hz, 64) : nullptr;
        if (refresh && interval && refresh->setObject("displayMinRefreshInterval", interval))
            self->setProperty("IOMFBDisplayRefresh", refresh);
        OSSafeReleaseNULL(interval);
        OSSafeReleaseNULL(refresh);
    }
    if (display == &gOuter) {
        if (!gInner.mapping) return false;
        gInner.mapping->retain();       // only marks the screen as present, never written
        display->mapping = gInner.mapping;
        setField<uint32_t>(self, kWidth, display->width = kOuterWidth);
        setField<uint32_t>(self, kHeight, display->height = kOuterHeight);
        display->rowBytes = kOuterRowBytes;
        return display->primary = true;
    }
    PE_Video video = {};
    IOService *provider = self->getProvider();
    if (!provider || PE_current_console(&video) || (spanVideo(video), false) || !video.v_baseAddr || !video.v_width ||
        !video.v_height ||
        video.v_depth != 32 || video.v_rotate || video.v_width > 16384 || video.v_height > 16384 ||
        video.v_rowBytes < video.v_width * 4 || video.v_rowBytes > UINT64_MAX / video.v_height) return false;
    // The scanout is ordinary memory the firmware reserved: write-combined stores reach it in rows.
    IOMemoryMap *mapping = provider->mapDeviceMemoryWithIndex(0, kIOMapWriteCombineCache);
    if (!mapping) return false;
    bool valid = mapping->getVirtualAddress() && mapping->getPhysicalAddress() == video.v_baseAddr &&
        mapping->getLength() == video.v_rowBytes * video.v_height;
    if (valid) {
        setField<uint32_t>(self, kWidth, (uint32_t)video.v_width);
        setField<uint32_t>(self, kHeight, (uint32_t)video.v_height);
        OSSafeReleaseNULL(display->mapping);
        display->mapping = mapping;
        mapping = nullptr;
        display->width = (uint32_t)video.v_width;
        display->height = (uint32_t)video.v_height;
        display->rowBytes = (uint32_t)video.v_rowBytes;
        display->primary = video.v_display == 1;
        valid = unitScalePolicy(video);
        // The firmware image does not survive the wider stride: start from black until the first frame.
        if (valid && gSpan.on) memset(reinterpret_cast<void *>(display->mapping->getVirtualAddress()), 0,
                                      (size_t)video.v_rowBytes * video.v_height);
        if (valid && display->primary) dpuHandoff();
    }
    OSSafeReleaseNULL(mapping);
    IOLog("zeta-display: start_hardware %ux%u row %lu primary %d -> %d\n", (unsigned)video.v_width,
        (unsigned)video.v_height, video.v_rowBytes, display->primary, valid);
    return valid;
}
// Which notification types the render server has registered, logged as the set changes.
void noteNotifications(IOService *self, Display *display) {
    unsigned mask = 0;
    for (unsigned type = 0; type < 8; ++type) {
        if (field<const void *>(self, kNotifyLists + 16 * type)) mask |= 1U << type;
    }
    if (mask == display->notifyMask) return;
    display->notifyMask = mask;
    IOLog("zeta-display: notification types %#x\n", mask);
}

uint64_t dSwapBegin(IOService *self) {
    // A vsync client's registration ends here too (sheng: selector 72 -> kickSwapQueue), which arms the tick.
    if (Display *display = displayFor(self)) {
        noteNotifications(self, display);
        armVsync(self, display);
    }
    kick(self);
    return 0;
}
// swap_queue drops a swap unless verify_swap returns true (tbz w0, #0); the original body returns false and the
// platform subclass overrides it. Accept one full-screen BGRA surface, or no surface at all (a blank screen), as
// sheng's validateSwap does; kick only presents what was accepted here.
bool dVerifySwap(IOService *self, const void *request) {
    Display *display = displayFor(self);
    if (!display || !request || bootArg("offline-legacy-validate") != 1) return false;
    noteNotifications(self, display);
    OSObject *surfaces[kLayers];
    memcpy(surfaces, reinterpret_cast<const unsigned char *>(request) + kRequestSurfaces, sizeof(surfaces));
    bool accepted = false;
    unsigned reason = 1;
    if (display->logicalPM && display->primary && display->mapping) {
        reason = 2;
        if (!surfaces[0] && !surfaces[1] && !surfaces[2]) {
            accepted = true;
        } else if (surfaces[0] && !surfaces[1] && !surfaces[2] && surfaces[0]->metaCast("IOSurface")) {
            reason = 3;
            IOMemoryDescriptor *memory = gBind.memory(surfaces[0]);
            accepted = gBind.width(surfaces[0]) >= display->width && gBind.height(surfaces[0]) >= display->height &&
                bgra(gBind.format(surfaces[0]), gBind.planes(surfaces[0])) && memory &&
                surfaceBounds(display->width, display->height, gBind.rowBytes(surfaces[0]), gBind.allocSize(surfaces[0]),
                    memory->getLength());
            if (!accepted && display->logged < 8) {
                display->logged++;
                IOLog("zeta-display: rejected surface %llux%llu format %#x planes %u stride %llu\n",
                    gBind.width(surfaces[0]), gBind.height(surfaces[0]), gBind.format(surfaces[0]),
                    gBind.planes(surfaces[0]), gBind.rowBytes(surfaces[0]));
            }
        }
    }
    if (accepted) {
        addValidated(display, request);
        if (display->logged < 8) {
            display->logged++;
            IOLog("zeta-display: swap %u accepted (%s)\n", field<uint32_t>(request, kRequestSwapID),
                surfaces[0] ? "surface" : "blank");
        }
    } else {
        removeValidated(display, request);
        if (display->logged < 8) {
            display->logged++;
            IOLog("zeta-display: swap %u not accepted (reason %u, layers %#x)\n",
                field<uint32_t>(request, kRequestSwapID), reason, field<uint32_t>(request, kRequestUpdated));
        }
    }
    return accepted;
}
// Selector 74 enumerates optional frame-info trace keys; the GOP backend has none.
IOReturn dSupportedFrameInfo(IOService *self, uint32_t, uint32_t *count, char *key, uint32_t *mask) {
    if (!count || !key || !mask) return kIOReturnBadArgument;
    *count = 0;
    *mask = 0;
    bzero(key, 64);
    return kIOReturnUnsupported;
}
// The original completion helper ignores the result; GOP has no completion telemetry.
IOReturn dCollectCompletionReports(IOService *self, uint32_t, void *, uint32_t *count, uint32_t) {
    if (count) *count = 0;
    return kIOReturnUnsupported;
}
// The GOP scanout keeps its last frame when the render server goes away: no dummy swap to program.
bool dWantsDummySwap(IOService *) {return false;}
template <unsigned N> __attribute__((noreturn, noinline)) void dGuard(IOService *self) {
    panic("zeta-display: IOMobileFramebufferLegacy slot %u has no GOP implementation (object %p, caller %p)", N,
        self, __builtin_return_address(0));
}
template <unsigned... N> struct GuardList {
    static void install() {((gTable[2 + N] = reinterpret_cast<uintptr_t>(&dGuard<N>)), ...);}
};

bool bind() {
    if (gBind.vtable) return true;
    Binding b = {};
    b.allocate = reinterpret_cast<void *(*)(size_t)>(native_kext_symbol(kFamily, "__ZN25IOMobileFramebufferLegacynwEm"));
    b.construct = reinterpret_cast<void (*)(void *, const OSMetaClass *)>(
        native_kext_symbol(kFamily, "__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass"));
    b.meta = reinterpret_cast<const OSMetaClass *>(native_kext_symbol(kFamily, "__ZN25IOMobileFramebufferLegacy10gMetaClassE"));
    uintptr_t table = native_kext_symbol(kFamily, "__ZTV25IOMobileFramebufferLegacy");
    b.width = reinterpret_cast<uint64_t (*)(const OSObject *)>(native_kext_symbol(kSurfaceKext, "__ZNK9IOSurface8getWidthEv"));
    b.height = reinterpret_cast<uint64_t (*)(const OSObject *)>(native_kext_symbol(kSurfaceKext, "__ZNK9IOSurface9getHeightEv"));
    b.rowBytes = reinterpret_cast<uint64_t (*)(const OSObject *)>(
        native_kext_symbol(kSurfaceKext, "__ZNK9IOSurface14getBytesPerRowEv"));
    b.allocSize = reinterpret_cast<uint64_t (*)(const OSObject *)>(
        native_kext_symbol(kSurfaceKext, "__ZNK9IOSurface12getAllocSizeEv"));
    b.format = reinterpret_cast<uint32_t (*)(const OSObject *)>(
        native_kext_symbol(kSurfaceKext, "__ZNK9IOSurface14getPixelFormatEv"));
    b.planes = reinterpret_cast<uint32_t (*)(const OSObject *)>(
        native_kext_symbol(kSurfaceKext, "__ZNK9IOSurface13getPlaneCountEv"));
    b.memory = reinterpret_cast<IOMemoryDescriptor *(*)(const OSObject *)>(
        native_kext_symbol(kSurfaceKext, "__ZNK9IOSurface19getMemoryDescriptorEv"));
    b.vsyncNotify = reinterpret_cast<void (*)(IOService *, uint64_t, uint64_t, uint64_t)>(
        native_kext_symbol(kFamily, "__ZN25IOMobileFramebufferLegacy26swap_notify_dispatch_gatedEyyy"));
    if (!b.allocate || !b.construct || !b.meta || !table || !b.width || !b.height || !b.rowBytes || !b.allocSize ||
        !b.format || !b.planes || !b.memory || !b.vsyncNotify) {
        IOLog("zeta-display: unresolved symbols (keepsyms=1 keeps the kext symbol tables)\n");
        return false;
    }
    b.vtable = reinterpret_cast<const uintptr_t *>(table) + 2;
    if (b.vtable[kSlots] != 0 || b.vtable[kSlots - 1] == 0) {
        IOLog("zeta-display: IOMobileFramebufferLegacy vtable is not %u slots\n", kSlots);
        return false;
    }
    for (const auto &entry : kOverridden) {
        if (b.vtable[entry.slot] != native_kext_symbol(kFamily, entry.symbol)) {
            IOLog("zeta-display: slot %u is not %s\n", entry.slot, entry.symbol);
            return false;
        }
    }
    // Every pure slot holds the same __cxa_pure_virtual.
    const uintptr_t pure = b.vtable[kSupportedFrameInfo];
    if (b.vtable[kCollectCompletionReports] != pure || b.vtable[kWantsDummySwap] != pure) return false;
    for (unsigned slot : kGuarded) {
        if (b.vtable[slot] != pure) {
            IOLog("zeta-display: slot %u is not pure\n", slot);
            return false;
        }
    }
    memcpy(gTable, b.vtable - 2, sizeof(gTable));
    memcpy(gOriginal, b.vtable, sizeof(gOriginal));
    auto set = [](unsigned slot, auto function) {gTable[2 + slot] = reinterpret_cast<uintptr_t>(function);};
    set(kFree, &dFree);
    set(kStart, &dStart);
    set(kStop, &dStop);
    set(kNewUserClient, &dNewUserClient);
    set(kSetPowerState, &dSetPowerState);
    set(kPowerAction, &dPowerAction);
    set(kSetProperties, &dSetProperties);
    set(kRegisterService, &dRegisterService);
    set(kIsMainDisplay, &dIsMainDisplay);
    set(kGetDotPitch, &dGetDotPitch);
    set(kStartHardware, &dStartHardware);
    set(kSwapBegin, &dSwapBegin);
    set(kVerifySwap, &dVerifySwap);
    set(kSupportedFrameInfo, &dSupportedFrameInfo);
    set(kCollectCompletionReports, &dCollectCompletionReports);
    set(kWantsDummySwap, &dWantsDummySwap);
    GuardList<317, 352, 353, 419, 420, 453>::install();
    gBind = b;
    return true;
}

// The original object, built as `new` builds a subclass instance, then given the vtable copy.
IOService *allocateDisplay(Display *slot) {
    const size_t size = gBind.meta->getClassSize();
    void *memory = gBind.allocate(size);
    if (!memory) return nullptr;
    gBind.construct(memory, gBind.meta);
    *reinterpret_cast<const uintptr_t **>(memory) = gTable + 2;
    auto display = reinterpret_cast<IOService *>(memory);
    *slot = {};
    slot->object = display;
    return display;
}
}  // namespace
// The command shell's "screen": one picture, taken and sent as above.
extern "C" void zeta_screen_picture(void) {gSnap.wanted = true;}
// From the GPU's user client, before the swap that shows it is completed (NativeAdrenoPublish.cpp); 0: the swap was copied.
extern "C" void native_legacy_show_picture(uint64_t physical, uint64_t bytes) {gScan.offeredBytes = bytes; gScan.offered = physical;}
// Shell: scan [on|off]. {allowed, on the screen now, shown directly, copied, errors}.
extern "C" void zeta_scan(int set, uint64_t out[5]) {
    if (set >= 0) gScan.allow = set != 0;
    out[0] = gScan.allow; out[1] = gScan.now; out[2] = gScan.direct; out[3] = gScan.copied; out[4] = gScan.errors;
}
namespace {
// The outer screen's node next to the inner one's, and the same original framebuffer class on it.
void startOuter(IOService *parent, IORegistryEntry *tree) {
    IOPlatformDevice *nub = new IOPlatformDevice;
    const char type[] = "display-subsystem";
    OSData *data = OSData::withBytes(type, sizeof(type));
    bool started = false;
    if (nub && data && nub->init()) {
        nub->setName("OuterFramebuffer");
        if (nub->attach(parent) && nub->start(parent) && nub->setProperty("device_type", data)) {
            nub->setName("outer-display", gIODTPlane);
            IOService *display = nub->attachToParent(tree, gIODTPlane) ? allocateDisplay(&gOuter) : nullptr;
            started = display && display->init() && display->attach(nub) && display->start(nub);
        }
    }
    OSSafeReleaseNULL(data);
    IOLog("zeta-display: outer screen started %d\n", started);
}
}  // namespace

// bsd_autoconf, after IOBSD is published (UniXNU offline-legacy-start): the IOSurface root matches the genuine
// resource, then the GOP nub and the original framebuffer with its overrides start under /arm-io.
void native_legacy_display_late_probe(void) {
    // The command shell on the USB log first (ZetaShell.c, zeta-shell=0 leaves it out), so it answers even if a probe below hangs.
    if (zeta_shell_start) zeta_shell_start();
    // The state-only AppleKeyStore (sheng KeyStoreProbe.cpp, UniXNU NativeKeyStoreEvents; offline-key-events=1 sheng-aks=1)
    // before launchd: keybagd, SpringBoard and the session daemons open it at their start.
    native_keystore_probe();
    // The EPSS cluster and L3 votes (CpuFreqProbe.cpp, sheng-cpufreq=<n>), as sheng's LegacyDisplayProbe starts them.
    sheng_cpufreq_probe();
    // Home presses through the original HID stack (HidInputProbe.cpp, offline-hid-input=1 offline-hid-home=1).
    zeta_hid_input_probe();
    // The touch digitizer's staged bring-up (TouchProbe.cpp, zeta-touch=<n>).
    zeta_touch_probe();
    // The Adreno power and clock observation (GpuPowerProbe.cpp, sheng-gpu-power=<n>).
    sheng_gpu_power_probe();
    if (bootArg("offline-mobile-graphics-load") != 1) return;
    kern_return_t surfaceLoad = OSKextLoadKextWithIdentifier(kSurfaceKext);
    kern_return_t familyLoad = OSKextLoadKextWithIdentifier(kFamily);
    // The macOS family's root class (sheng's iOS 17 one is named IOCoreSurfaceRoot).
    OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
    IOService *root = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    IOLog("zeta-display: IOSurface %#x family %#x surface root %d\n", surfaceLoad, familyLoad, root != nullptr);
    OSSafeReleaseNULL(root);
    OSSafeReleaseNULL(matching);
    if (surfaceLoad || familyLoad || !bind()) return;
    PE_Video video = {};
    if (PE_current_console(&video) || (spanVideo(video), false) || !video.v_baseAddr || !video.v_width || !video.v_height ||
        video.v_depth != 32 ||
        video.v_rotate || video.v_rowBytes < video.v_width * 4 || video.v_height > 16384) return;
    Display *slot = displayFor(nullptr);
    if (!slot) return;
    // The firmware framebuffer resource, at the GOP hand-off's address and extent. No Apple or vendor compatible,
    // panel timing or fence is invented.
    IOPlatformDevice *nub = new IOPlatformDevice;
    IOService *parent = IOService::getResourceService();
    IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
    OSArray *ranges = OSArray::withCapacity(1);
    IORegistryEntry *tree = nullptr;
    IOService *display = nullptr;
    bool nubAttached = false, nubStarted = false, treeAttached = false, attached = false, started = false;
    if (nub && memory && ranges && parent && nub->init()) {
        ranges->setObject(memory);
        nub->setDeviceMemory(ranges);
        nub->setName("NativeGOPFramebuffer");
        nubAttached = nub->attach(parent);
        nubStarted = nubAttached && nub->start(parent);
    }
    if (nubStarted && bootArg("offline-legacy-phase") == 4) {
        // backboardd counts the display pipes under /arm-io.
        tree = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
        const char type[] = "display-subsystem";
        OSData *data = OSData::withBytes(type, sizeof(type));
        if (tree && data && nub->setProperty("device_type", data)) {
            nub->setName("gop-display", gIODTPlane);
            treeAttached = nub->attachToParent(tree, gIODTPlane);
        }
        OSSafeReleaseNULL(data);
    }
    if (treeAttached) display = allocateDisplay(slot);
    if (display && display->init()) {
        attached = display->attach(nub);
        started = attached && display->start(nub);
    }
    IOLog("zeta-display: nub %d/%d tree %d display %p attached %d started %d\n", nubAttached, nubStarted, treeAttached,
        display, attached, started);
    if (started && bootArg("sheng-fb-gpu") == 1) {
        // sheng LegacyDisplayProbe: the hand-off presenter hangs off the resources, not the display node (the original display
        // code enumerates that node's children), and maps the scanout through the nub.
        IOService *handoff = native_gop_presenter_create();
        bool handoffAttached = false;
        if (handoff) native_gop_presenter_set_source(handoff, nub);
        if (handoff && handoff->init() && (handoffAttached = handoff->attach(parent)) && handoff->start(parent)) {
            gHandoff = handoff;
        } else {
            if (handoffAttached) handoff->detach(parent);
            OSSafeReleaseNULL(handoff);
        }
        IOLog("zeta-display: GPU hand-off presenter %d\n", gHandoff != nullptr);
    }
    if (started) {
        startOuter(parent, tree);
        OSSafeReleaseNULL(tree);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        return;
    }
    if (attached) display->detach(nub);
    if (display) display->release();
    if (treeAttached) nub->detachFromParent(tree, gIODTPlane);
    if (nubStarted) nub->stop(parent);
    if (nubAttached) nub->detach(parent);
    OSSafeReleaseNULL(tree);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(memory);
    OSSafeReleaseNULL(nub);
}

// NativeGOPPresenter's completion (any thread): the swap is finished on the display's work loop, as sheng's gpuComplete.
extern "C" void native_legacy_gpu_complete(void *object, int status) {
    auto self = static_cast<IOService *>(object);
    if (!self) return;
    IOWorkLoop *loop = self->getWorkLoop();
    auto action = [](OSObject *owner, void *value, void *, void *, void *) -> IOReturn {
        finishGpuSwap(static_cast<IOService *>(owner), int(intptr_t(value)));
        return kIOReturnSuccess;
    };
    if (loop) loop->runAction(action, self, reinterpret_cast<void *>(intptr_t(status)));
    else finishGpuSwap(self, status);
}
// The presenter checks its scanout against the console's geometry; zeta scans the spanned frame.
extern "C" void native_gop_presenter_video(PE_Video *video) {spanVideo(*video);}

// frames [n]: the last pictures: the time since the one before came, and from coming to being on the screen.
extern "C" void zeta_shell_line(const char *, ...) __attribute__((format(printf, 1, 2)));
extern "C" int zeta_frames_shell(unsigned wanted) {
    const unsigned count = __atomic_load_n(&gFrameCount, __ATOMIC_ACQUIRE);
    if (wanted >= kFrameLog) wanted = kFrameLog - 1;
    if (wanted > count) wanted = count;
    for (unsigned i = count - wanted; i != count; ++i) {
        const FrameTimes f = gFrames[i % kFrameLog];
        const uint64_t before = i ? gFrames[(i - 1) % kFrameLog].begun : f.begun;
        zeta_shell_line("frame %u swap %u at %llu us, %llu after the last, shown in %llu", i, f.swap, f.begun * 10 / 192,
            (f.begun - before) * 10 / 192, (f.shown - f.begun) * 10 / 192);
    }
    return 0;
}
