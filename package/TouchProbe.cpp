// SPDX-License-Identifier: BSD-2-Clause-Patent
// Surface Duo 2 touch digitizer ("d6_hid", Microsoft HID over SPI) bring-up, staged like sheng package/TouchProbe.cpp.
// Default off. `zeta-touch=<n>`:
//   1  read-only: the QUP0 SE4 clocks, the S4 DFS levels, the SPI, reset and interrupt pins
//   2  vote the clocks, mux the pins, read the GENI engine identity
//   3  GENI SPI init and clock, reset the digitizer, then the HID-over-SPI handshake: reset response, device descriptor,
//      report descriptor (logged in hex)
//   4  also log the input reports it sends for zeta-touch-listen=<s> (default 30 seconds, 1 with UI HID enabled): report id, length, first bytes
// `zeta-touch-mt=1` then switches the firmware to heat frames as the stock HAL does (feature 0x05, panel state 0x38) and reads
// them for zeta-touch-listen2=<s> (default 0 = for good): each panel's 21 x 30 grid goes through the stock heat
// library's finger path (HeatTouch.h), and the contacts, mapped into the spanned screen (zeta-touch-flip=<bits>), are
// published for the digitizer in HidInputProbe.cpp (zeta-touch-hid=1).
// `zeta-swipe=<s>`: sheng's scripted input, s seconds after the probe starts (see swipeThread).
// `zeta-touch-hz=<Hz>` (default 8 MHz, the DT allows 32 MHz), `zeta-touch-dma=1` lets an engine whose FIFO interface is
// disabled use the SE DMA engine through an apps SMMU bypass stream (sheng's path).
//
// Board (surface-duo2-kernel surface-duo2-touch.dtsi, lahaina-qupv3.dtsi, lahaina-pinctrl.dtsi, gcc-lahaina.c):
//   qupv3_se4_spi spi@990000 (0x4000) of wrapper qupv3_0 @ 0x9c0000, iommus <&apps_smmu 0x5a3 0>; clocks
//   GCC_QUPV3_WRAP0_S4_CLK (halt 0x174cc, vote 0x52008 bit 14, RCG 0x174d0 DFS), WRAP_0_M_AHB (0x17004, bit 6),
//   WRAP_0_S_AHB (0x17008, bit 7), WRAP0_CORE (0x23000, bit 8), WRAP0_CORE_2X (0x23008, bit 9); GPLL0 vote 0x52018 bit 0.
//   Pins gpio20..23 function qup4 (slot 1), 6 mA, no pull. d6_hid@0: spi-max-frequency 32 MHz, mode 0, interrupt gpio84
//   falling edge with pull-up, reset gpio8 (low = reset), vdd-supply pm8350c_l3, hid-descr-addr 1.
// Protocol (surface-duo2-kernel drivers/hid/spi-hid/spi-hid-core.[ch]): an input read is a read approval
// {0x0b, register 23:0, 0xff} then the 4-byte header {version 3:0 = 2, type 7:4 | fragment, length in 4-byte words 11:0,
// sync 0x5a} under one chip select, and again for the body {length 15:0 including these 3 bytes, content id, content}.
// An output is {0x02, register 23:0, version 2 | length 3:0 << 4, length 11:4} then the body {content type, length, id,
// content} padded to 4 bytes. Reset -> reset response (3) -> the host writes 4 zero bytes to the descriptor register ->
// device descriptor (7) -> a command (content type 0) to its report descriptor register -> report descriptor (8).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <string.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
extern "C" {
// UniXNU drivers/NativeGeniSpi, compiled here as C++: its nested struct geni_dma is geni_spi::geni_dma in C++ scope.
#include "../../drivers/NativeGeniSpi/GeniSpi.h"
#define geni_dma geni_spi::geni_dma
#include "../../drivers/NativeGeniSpi/GeniSpi.c"
#undef geni_dma
#include "SmmuBypass.h"
}
#include "HeatTouch.h"

extern "C" {
// [0] stage reached, [1] last error, [2] reset responses, [3] input reports, [4] bad headers
volatile int32_t zeta_touch_stats[5];
void zeta_touch_probe(void);
}

// The finger set for the digitizer in HidInputProbe.cpp (sheng TouchProbe.cpp's publish): a seqlock, odd while it is written, and
// the consumer's sink, called after each frame.
extern "C" {
volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}
extern "C" kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern "C" void gic_v3_spi_mask(uint32_t intid);
extern "C" void zeta_pace_boost(unsigned ms);   // CpuFreqProbe.cpp: full speed while the phone is used
extern "C" bool zeta_panel_asleep(void);         // DsiPanel.cpp
static void (*gTouchSink)(void *);
static void *gTouchSinkContext;
extern "C" void native_touch_set_sink(void (*sink)(void *), void *context) {
    gTouchSinkContext = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

namespace {
// sheng TouchProbe.cpp's publish: the finger set under the seqlock, then the sink. Coordinates 0..32767 across the span.
// Nothing while the panels sleep, as an iPhone's digitizer: a finger that lands on the dark screen (a pocket's too) stays unseen until it
// lifts, one that was down when the screen went dark lifts. iOS asks its own digitizer for that (backboardd's UISensor mode), and took
// touches on the dark lock screen for real ones here: a swipe unlocked the phone, a tap opened a program (2026-12-27).
bool gDarkTouch;
void publish(unsigned count, const int *ids, const int *xs, const int *ys) {
    if (count && zeta_panel_asleep()) gDarkTouch = true;
    if (gDarkTouch) {
        gDarkTouch = count != 0;
        if (!native_touch_count) return;
        count = 0;
    }
    zeta_pace_boost(2500);
    native_touch_seq = native_touch_seq + 1;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    for (unsigned i = 0; i < count && i < 12; ++i) {native_touch_xs[i] = xs[i]; native_touch_ys[i] = ys[i]; native_touch_ids[i] = ids[i];}
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = native_touch_seq + 1;
    if (void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE)) sink(gTouchSinkContext);
}
// sheng TouchProbe.cpp's gScriptedDown: while a scripted stroke holds a contact, the panel's own frames publish nothing (sheng int-283:
// the panel's empty frames lifted the scripted contact after every frame, so no swipe reached the UI).
volatile bool gScripted;
// sheng's stroke: one contact from (x, y0) to (x, y1) over `frames` frames 8 ms apart, then its lift; coordinates 0..32767.
void stroke(int id, int x, int y0, int y1, unsigned frames) {
    gScripted = true;
    for (unsigned f = 0; f <= frames; ++f) {
        const int y = y0 + (y1 - y0) * (int)f / (int)frames;
        publish(1, &id, &x, &y);
        IOSleep(8);
    }
    publish(0, &id, &x, &y1);
    gScripted = false;
}
// The kernel shell's finger: from (x, y) to (x2, y2) in ms milliseconds.
void finger(int x, int y, int x2, int y2, unsigned ms) {
    const int id = 7, steps = (int)ms / 8 + 1;
    gScripted = true;
    for (int f = 0; f <= steps; ++f) {
        const int px = x + (x2 - x) * f / steps, py = y + (y2 - y) * f / steps;
        publish(1, &id, &px, &py);
        IOSleep(8);
    }
    publish(0, &id, &x2, &y2);
    gScripted = false;
}
// zeta-swipe=<s>: s seconds after the probe starts, swipes up from the bottom edge (y 0.999 to 0.55) as sheng's swipe run
// ends its scenes: one at the middle of the span (the Hello screen's home indicator), one at the middle of the right panel,
// and both again a minute later. It shows whether a swipe that starts on the edge reaches the UI without anyone at the phone.
void swipeThread(void *parameter, wait_result_t) {
    IOSleep((uint32_t)(uintptr_t)parameter * 1000);
    for (unsigned round = 0; round < 2; ++round) {
        IOLog("zeta-touch: scripted swipe %u, centre\n", round);
        stroke(30, 16384, 32734, 18022, 30);
        IOSleep(5000);
        IOLog("zeta-touch: scripted swipe %u, right panel\n", round);
        stroke(31, 24900, 32734, 18022, 30);
        IOSleep(55000);
    }
    IOLog("zeta-touch: scripted swipes done\n");
}
constexpr uint64_t kGcc = 0x00100000, kGccLength = 0x60000;
constexpr uint32_t kVote = 0x52008, kGpll0Vote = 0x52018, kGpll0Mode = 0x0;
constexpr uint32_t kVoteBits = 1u << 6 | 1u << 7 | 1u << 8 | 1u << 9 | 1u << 14;
constexpr uint32_t kHaltMAhb = 0x17004, kHaltSAhb = 0x17008, kHaltCore = 0x23000, kHaltCore2x = 0x23008, kHaltS4 = 0x174cc;
constexpr uint32_t kS4Rcg = 0x174d0;
constexpr unsigned kDfsLevels = 8;
constexpr uint64_t kTlmm = 0x0f100000;
constexpr unsigned kSpiPins[] = {20, 21, 22, 23}, kResetPin = 8, kIrqPin = 84;
constexpr uint64_t kWrapper = 0x009c0000, kSe = 0x00990000;
constexpr uint64_t kAppsSmmu = 0x15000000, kAppsSmmuLength = 0xd0000;
constexpr uint16_t kStream = 0x5a3;
constexpr uint32_t kDescriptorRegister = 1, kDefaultInputRegister = 0x1000;
constexpr size_t kBuffer = 16 * 1024;

unsigned bootArg(const char *name, unsigned fallback = 0) {
    unsigned value = fallback;
    PE_parse_boot_argn(name, &value, sizeof(value));
    return value;
}
struct Mmio {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0;
    bool open(uint64_t physical, uint64_t length) {
        IODeviceMemory *memory = IODeviceMemory::withRange(physical, length);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (memory) memory->release();
        va = map ? (uintptr_t)map->getVirtualAddress() : 0;
        return va != 0;
    }
    uint32_t rd(uint32_t offset) const {return *reinterpret_cast<volatile uint32_t *>(va + offset);}
    void wr(uint32_t offset, uint32_t value) const {
        *reinterpret_cast<volatile uint32_t *>(va + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};
uint32_t ioRd(void *ctx, uint32_t reg) {return static_cast<Mmio *>(ctx)->rd(reg);}
void ioWr(void *ctx, uint32_t reg, uint32_t value) {static_cast<Mmio *>(ctx)->wr(reg, value);}
uint32_t smmuRd(void *ctx, unsigned reg) {return static_cast<Mmio *>(ctx)->rd(reg);}
void smmuWr(void *ctx, unsigned reg, uint32_t value) {static_cast<Mmio *>(ctx)->wr(reg, value);}
// Short waits spin on the counter (sheng: IODelay blocks the thread for every 1 us status poll).
void ioDelayUs(void *, unsigned us) {
    if (us > 50) {IODelay(us); return;}
    uint64_t frequency = 0, start = 0, now = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = (frequency ? frequency : 19200000) * us / 1000000 + 1;
    do {__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));} while (now - start < ticks);
}
void cacheRange(void *p, size_t length, int op) {   // 0 clean, 1 clean+invalidate, 2 invalidate
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < reinterpret_cast<uintptr_t>(p) + length; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
void dmaClean(void *, void *p, size_t n) {cacheRange(p, n, 0);}
void dmaCleanInval(void *, void *p, size_t n) {cacheRange(p, n, 1);}
void dmaInval(void *, void *p, size_t n) {cacheRange(p, n, 2);}

void hex(const char *tag, const uint8_t *bytes, size_t length) {
    static const char kHex[] = "0123456789abcdef";
    char text[2 * 32 + 1];
    for (size_t at = 0; at < length; at += 32) {
        const size_t count = length - at < 32 ? length - at : 32;
        for (size_t i = 0; i < count; ++i) {
            text[2 * i] = kHex[bytes[at + i] >> 4];
            text[2 * i + 1] = kHex[bytes[at + i] & 15];
        }
        text[2 * count] = 0;
        IOLog("zeta-touch: %s %04lx: %s\n", tag, (unsigned long)at, text);
    }
}
void fail(int stage, int code, const char *what) {
    zeta_touch_stats[1] = code;
    IOLog("zeta-touch: stage %d failed (%d): %s\n", stage, code, what);
}

static volatile unsigned gSwitchTest;
struct Touch {
    Mmio gcc, tlmm[6], wrapper, se, smmu;   // tlmm: SPI pins 20..23, reset 8, interrupt 84
    struct geni_spi spi = {};
    IOBufferMemoryDescriptor *dmaMemory = nullptr;
    uint64_t levelHz[kDfsLevels] = {};
    uint8_t *in = nullptr, *out = nullptr;
    uint32_t inputRegister = kDefaultInputRegister;
    uint16_t reportDescriptorRegister = 0, reportDescriptorLength = 0, outputRegister = 0, maxInput = 0;

    bool map() {
        if (!gcc.open(kGcc, kGccLength)) return false;
        for (unsigned i = 0; i < 4; ++i) if (!tlmm[i].open(kTlmm + kSpiPins[i] * 0x1000ULL, 0x1000)) return false;
        return tlmm[4].open(kTlmm + kResetPin * 0x1000ULL, 0x1000) && tlmm[5].open(kTlmm + kIrqPin * 0x1000ULL, 0x1000);
    }
    // clk-rcg2 DFS level rates (sheng TouchBoard.h tb_dfs_level_hz; gcc_parent_map_0: 0 XO, 1 GPLL0 600 MHz, 6 GPLL0/2).
    void readLevels() {
        for (unsigned l = 0; l < kDfsLevels; ++l) {
            const uint32_t cfg = gcc.rd(kS4Rcg + 0x1c + 4 * l), m = gcc.rd(kS4Rcg + 0x5c + 4 * l), n = gcc.rd(kS4Rcg + 0x9c + 4 * l);
            const unsigned source = (cfg >> 8) & 7, mode = (cfg >> 12) & 3, hid = cfg & 0x1f;
            uint64_t rate = source == 0 ? 19200000ULL : source == 1 ? 600000000ULL : source == 6 ? 300000000ULL : 0;
            if (hid) rate = rate * 2 / (hid + 1);
            if (mode) {
                const uint32_t mm = m & 0xffff, nn = ((~n) & 0xffff) + mm;
                if (nn) rate = rate * mm / nn;
            }
            levelHz[l] = rate;
        }
    }
    void snapshot(const char *when) {
        readLevels();
        IOLog("zeta-touch: %s: vote %#x gpll0 %#x m_ahb %#x s_ahb %#x core %#x core2x %#x s4 %#x dfs %#x levels %llu %llu %llu %llu "
              "%llu %llu %llu %llu\n", when, gcc.rd(kVote), gcc.rd(kGpll0Mode), gcc.rd(kHaltMAhb), gcc.rd(kHaltSAhb),
              gcc.rd(kHaltCore), gcc.rd(kHaltCore2x), gcc.rd(kHaltS4), gcc.rd(kS4Rcg + 0x14), levelHz[0], levelHz[1], levelHz[2],
              levelHz[3], levelHz[4], levelHz[5], levelHz[6], levelHz[7]);
        IOLog("zeta-touch: %s: pins 20-23 %#x %#x %#x %#x reset %#x/%#x irq %#x/%#x\n", when, tlmm[0].rd(0), tlmm[1].rd(0),
              tlmm[2].rd(0), tlmm[3].rd(0), tlmm[4].rd(0), tlmm[4].rd(4), tlmm[5].rd(0), tlmm[5].rd(4));
    }
    bool enable() {
        gcc.wr(kGpll0Vote, gcc.rd(kGpll0Vote) | 1);
        for (unsigned i = 0; i < 10000 && !(gcc.rd(kGpll0Mode) & (1u << 31)); ++i) IODelay(10);
        gcc.wr(kVote, gcc.rd(kVote) | kVoteBits);
        // A branch with hardware clock gating (bit 1) may read CLK_OFF while idle.
        auto running = [](uint32_t cbcr) {return !(cbcr & (1u << 31)) || (cbcr & 2u);};
        bool ok = false;
        for (unsigned i = 0; i < 2000 && !ok; ++i) {
            ok = running(gcc.rd(kHaltMAhb)) && running(gcc.rd(kHaltSAhb)) && !(gcc.rd(kHaltCore) & (1u << 31)) &&
                 !(gcc.rd(kHaltCore2x) & (1u << 31)) && !(gcc.rd(kHaltS4) & (1u << 31));
            if (!ok) IODelay(10);
        }
        snapshot("voted");
        if (!ok) return false;
        // qup4 = function slot 1, drive 6 mA = code 2, no pull.
        for (unsigned i = 0; i < 4; ++i) tlmm[i].wr(0, 1u << 2 | 2u << 6);
        // Interrupt: GPIO input with pull-up. Reset: GPIO output, 2 mA, driven low until the handshake.
        tlmm[5].wr(0, 3u);
        tlmm[4].wr(4, 0);
        tlmm[4].wr(0, 1u << 9);
        if (!wrapper.open(kWrapper, 0x2000) || !se.open(kSe, 0x4000)) return false;
        spi.se = (struct geni_io){&se, ioRd, ioWr, ioDelayUs};
        spi.wrapper = (struct geni_io){&wrapper, ioRd, ioWr, ioDelayUs};
        const int r = geni_spi_read_info(&spi);
        IOLog("zeta-touch: engine qup %#x fw %#x protocol %u if_disable %#x hw_param0 %#x fifo depth %u width %u -> %d\n",
              spi.info.qup_hw_version, spi.info.fw_revision, spi.info.protocol, spi.info.if_disable, spi.info.hw_param0,
              spi.info.tx_fifo_depth, spi.info.fifo_width_bits, r);
        return r == 0;
    }
    bool prepareDma() {
        dmaMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 2 * kBuffer, 0xfffffff000ULL);
        if (!dmaMemory || dmaMemory->prepare() != kIOReturnSuccess) return false;
        IOByteCount segment = 0;
        const uint64_t physical = dmaMemory->getPhysicalSegment(0, &segment);
        auto virt = static_cast<uint8_t *>(dmaMemory->getBytesNoCopy());
        if (!virt || !physical || segment < 2 * kBuffer || !smmu.open(kAppsSmmu, kAppsSmmuLength)) return false;
        memset(virt, 0, 2 * kBuffer);
        cacheRange(virt, 2 * kBuffer, 1);
        struct smmu_io io = {&smmu, smmuRd, smmuWr};
        struct smmu_plan plan = smmu_plan_bypass(&io, kStream, physical, 2 * kBuffer);
        const char *error = plan.error ? plan.error : smmu_configure_bypass(&io, &plan, kStream);
        IOLog("zeta-touch: smmu stream %#x slot %u bank %u reuse %d ready %d dma %#llx: %s\n", kStream, plan.slot, plan.bank,
              plan.reuse, plan.bank_ready, physical, error ? error : "ok");
        if (error) return false;
        spi.use_dma = 1;
        spi.dma = geni_spi::geni_dma{nullptr, dmaClean, dmaCleanInval, dmaInval, virt, virt + kBuffer, physical,
                                               physical + kBuffer, kBuffer};
        return true;
    }
    bool openBus() {
        spi.poll_limit = 400000;
        spi.poll_only = 2;
        if (spi.info.fifo_disabled) {
            if (bootArg("zeta-touch-dma") != 1) {fail(3, -95, "FIFO interface disabled; zeta-touch-dma=1 allows the SE DMA path"); return false;}
            if (!prepareDma()) {fail(3, -12, "SE DMA / SMMU bypass"); return false;}
        }
        int r = geni_spi_init(&spi);
        if (r) {fail(3, r, "geni_spi_init"); return false;}
        const unsigned target = bootArg("zeta-touch-hz", 8000000);
        // The highest SPI rate not above the target over the DFS levels (sheng tb_choose_clock).
        unsigned level = 0, divider = 0;
        uint64_t best = 0;
        for (unsigned l = 0; l < kDfsLevels; ++l) {
            if (!levelHz[l] || !spi.oversampling) continue;
            uint64_t d = (levelHz[l] + (uint64_t)spi.oversampling * target - 1) / ((uint64_t)spi.oversampling * target);
            if (d < 1) d = 1;
            if (d > 0xfff) continue;
            const uint64_t actual = levelHz[l] / (spi.oversampling * d);
            if (actual <= target && actual > best) {best = actual; level = l; divider = (unsigned)d;}
        }
        if (!best) {fail(3, -22, "no DFS level for the SPI rate"); return false;}
        r = geni_spi_set_clock(&spi, target, (unsigned)levelHz[level], level);
        if (!r) r = geni_spi_setup(&spi, 0, 0);
        IOLog("zeta-touch: spi %s, level %u (%llu Hz) divider %u -> %llu Hz, oversampling %u: %d\n",
              spi.use_dma ? "dma" : "fifo", level, levelHz[level], divider, best, spi.oversampling, r);
        if (r) fail(3, r, "geni clock/setup");
        return r == 0;
    }
    bool irqLow() const {return !(tlmm[5].rd(4) & 1);}
    // The controller pulls pin 84 low while it has a report: a level interrupt of the pin block (lahaina.dtsi: tlmm, GIC_SPI 208). Pin
    // registers as in pinctrl-lahaina.c: +8 enable 0, polarity 1, detection 2..3, raw status 4, target 5..7 (3 = these processors); +12 status.
    enum : uint32_t {kPinInterrupt = 32 + 208, kPinQuiet = 1u << 4 | 3u << 5, kPinArmed = kPinQuiet | 1};
    volatile uint32_t pinCame = 0, pinStrays = 0;
    bool pinInterrupt = false;
    unsigned pinMissed = 0;
    static void pinArrived(void *context, uint32_t) {
        Touch *const t = static_cast<Touch *>(context);
        if ((t->tlmm[5].rd(8) & 1) && (t->tlmm[5].rd(12) & 1)) {
            t->tlmm[5].wr(8, kPinQuiet);   // quiet until the report has been read
            t->pinCame = t->pinCame + 1;
            thread_wakeup((event_t)&t->pinCame);
        } else if ((t->pinStrays = t->pinStrays + 1) == 2000) gic_v3_spi_mask(kPinInterrupt);   // another pin's, and nobody answers it
    }
    void usePinInterrupt() {
        tlmm[5].wr(8, kPinQuiet);
        tlmm[5].wr(12, 0);
        pinInterrupt = gic_v3_spi_attach(kPinInterrupt, false, pinArrived, this) == KERN_SUCCESS;
        IOLog("zeta-touch: the controller's interrupt %s\n", pinInterrupt ? "is used" : "could NOT be attached: looking every 0.1 ms");
    }
    bool waitIrq(unsigned ms) {
        if (pinInterrupt) {
            if (irqLow()) return true;
            uint64_t until;
            clock_interval_to_deadline(ms, kMillisecondScale, &until);
            const uint32_t before = pinCame;
            assert_wait_deadline((event_t)&pinCame, THREAD_UNINT, until);
            tlmm[5].wr(12, 0);
            tlmm[5].wr(8, kPinArmed);
            thread_block(THREAD_CONTINUE_NULL);
            tlmm[5].wr(8, kPinQuiet);
            const bool low = irqLow();
            if (low && pinCame == before && mach_absolute_time() >= until && ++pinMissed == 3) {
                pinInterrupt = false;
                IOLog("zeta-touch: reports came WITHOUT the interrupt (%u others'): looking every 0.1 ms again\n", pinStrays);
            }
            return low;
        }
        for (unsigned i = 0; i < ms * 10; ++i) {
            if (irqLow()) return true;
            IODelay(100);
        }
        return false;
    }
    int xfer(const uint8_t *tx, uint8_t *rx, size_t length, int keep) {return geni_spi_transfer(&spi, tx, rx, length, keep);}
    // One input: header then body, each behind a read approval. Returns the report type, or a negative error.
    int input(size_t *length) {
        const uint8_t approval[5] = {0x0b, (uint8_t)(inputRegister >> 16), (uint8_t)(inputRegister >> 8), (uint8_t)inputRegister, 0xff};
        uint8_t header[4] = {};
        int r = xfer(approval, nullptr, 5, 1);
        if (!r) r = xfer(nullptr, header, 4, 0);
        if (r) return r;
        const unsigned version = header[0] & 15, type = header[0] >> 4, words = (header[1] >> 4) | (unsigned)header[2] << 4;
        if (header[3] != 0x5a || version != 2 || !words || words * 4 > kBuffer) {
            if (zeta_touch_stats[4]++ < 8) hex("bad header", header, 4);
            return -71;
        }
        *length = words * 4;
        r = xfer(approval, nullptr, 5, 1);
        if (!r) r = xfer(nullptr, in, *length, 0);
        return r ? r : (int)type;
    }
    int output(uint32_t reg, const uint8_t *body, size_t length) {
        const size_t padded = (length + 3) & ~3ul;
        out[0] = 0x02;
        out[1] = (uint8_t)(reg >> 16);
        out[2] = (uint8_t)(reg >> 8);
        out[3] = (uint8_t)reg;
        out[4] = (uint8_t)(0x02 | (padded & 15) << 4);
        out[5] = (uint8_t)(padded >> 4);
        memcpy(out + 6, body, length);
        memset(out + 6 + length, 0, padded - length);
        return xfer(out, nullptr, 6 + padded, 0);
    }
    // Waits for the next input of `want` (other types are logged and skipped).
    int await(int want, unsigned ms, size_t *length) {
        // A finger on the glass sends reports all the time: only the time limits the wait.
        const uint64_t until = mach_absolute_time() + (uint64_t)ms * 19200;
        for (unsigned tries = 0; mach_absolute_time() < until; ++tries) {
            if (!waitIrq(ms)) return -110;
            const int type = input(length);
            if (type == want) return type;
            if (tries >= 8) continue;
            IOLog("zeta-touch: waiting for type %d, got %d (%lu bytes)\n", want, type, (unsigned long)*length);
            if (type >= 0) hex("skipped", in, *length < 32 ? *length : 32);
        }
        return -5;
    }
    bool handshake() {
        tlmm[4].wr(4, 0);
        IOSleep(10);
        const bool before = irqLow();
        tlmm[4].wr(4, 2);
        IOSleep(5);
        size_t length = 0;
        int r = await(3, 1000, &length);
        IOLog("zeta-touch: reset response %d (irq low before release %d)\n", r, before);
        if (r < 0) {fail(3, r, "no reset response (is pm8350c L3 powered?)"); return false;}
        zeta_touch_stats[2]++;
        const uint8_t zero[4] = {};
        r = output(kDescriptorRegister, zero, 4);
        if (!r) r = await(7, 1000, &length);
        if (r < 0) {fail(3, r, "device descriptor"); return false;}
        hex("device descriptor", in, length < 64 ? length : 64);
        const uint8_t *d = in + 3;
        auto le16 = [&](unsigned at) {return (uint16_t)(d[at] | d[at + 1] << 8);};
        reportDescriptorLength = le16(4);
        reportDescriptorRegister = le16(6);
        inputRegister = le16(8);
        maxInput = le16(10);
        outputRegister = le16(12);
        IOLog("zeta-touch: device descriptor: length %u version %#x report descriptor %u @ %#x input %#x max %u output %#x max %u "
              "command %#x vendor %#06x product %#06x version %#x flags %#x\n", le16(0), le16(2), reportDescriptorLength,
              reportDescriptorRegister, inputRegister, maxInput, outputRegister, le16(14), le16(16), le16(18), le16(20), le16(22),
              le16(24));
        if (!inputRegister) inputRegister = kDefaultInputRegister;
        const uint8_t command[4] = {0x00, 0x03, 0x00, 0x00};
        r = output(reportDescriptorRegister, command, 4);
        if (!r) r = await(8, 1000, &length);
        if (r < 0) {fail(3, r, "report descriptor"); return false;}
        const size_t content = (size_t)(in[0] | in[1] << 8) - 3;
        IOLog("zeta-touch: report descriptor %lu bytes (device descriptor says %u)\n", (unsigned long)content, reportDescriptorLength);
        hex("report descriptor", in + 3, content < length - 3 ? content : length - 3);
        return true;
    }
    // Feature requests go to the output register like the stock spi-hid driver's set/get_request(): a body of
    // {content type, content length (3 + payload), report id} and the payload.
    int setFeature(uint8_t id, const uint8_t *payload, size_t length) {
        uint8_t body[4 + 256] = {};
        const size_t content = length + 3;
        body[0] = 3;
        body[1] = (uint8_t)content;
        body[2] = (uint8_t)(content >> 8);
        body[3] = id;
        memcpy(body + 4, payload, length);
        return output(outputRegister, body, 4 + content);
    }
    int getFeature(uint8_t id, size_t *length) {
        // Content length 3 makes a 7-byte body, which the stock driver pads to 8.
        const uint8_t body[7] = {4, 3, 0, id};
        int r = output(outputRegister, body, sizeof(body));
        return r ? r : await(5, 1000, length);
    }
    // The stock touch HAL switches the firmware to MT mode by setting feature 0x05 to 1 through hidraw with a
    // 188-byte buffer ("switching FW to MT mode"); zeta-touch-mt=<v> sends the same request with value v.
    // An output report as the stock spi-hid driver sends one (spi_hid_ll_output_report): content type 5, the report id, the payload.
    int outputReport(uint8_t id, const uint8_t *payload, size_t length) {
        uint8_t body[4 + 64] = {};
        const size_t content = length + 3;
        body[0] = 5;
        body[1] = (uint8_t)content;
        body[2] = (uint8_t)(content >> 8);
        body[3] = id;
        memcpy(body + 4, payload, length);
        return output(outputRegister, body, 4 + content);
    }
    // One switch, true when the controller itself says that it is in the wanted mode.
    bool switchMode(unsigned value, int *sent, int *answered) {
        size_t length = 0;
        const uint8_t payload[187] = {(uint8_t)value};
        spi.error_irq = 0;
        *sent = setFeature(0x05, payload, sizeof(payload));
        IOSleep(50);
        *answered = getFeature(0x05, &length);
        return *answered >= 0 && length >= 4 && in[2] == 0x05 && in[3] == value;
    }
    unsigned wanted = 0;
    uint64_t lastSwitch = 0;
    void mode(unsigned value) {
        int r = 0, answered = 0;
        bool done = false;
        wanted = value;
        for (unsigned round = 1; round <= 5 && !done; ++round) {
            done = switchMode(value, &r, &answered);
            IOLog("zeta-touch: set feature 0x05 = %u: %d, answer %d, %s (try %u, engine %#x)\n", value, r, answered,
                  done ? "switched" : "NOT switched", round, spi.error_irq);
        }
        lastSwitch = mach_absolute_time();
        // Vendor output report 0x38 (usages 0x39.., one bit each) is not something the stock HAL or heat library sends on
        // this path; zeta-touch-panels=<bits> sends it only for experiments.
        unsigned panelBits = 0;
        if (PE_parse_boot_argn("zeta-touch-panels", &panelBits, sizeof(panelBits))) {
            const uint8_t panels = (uint8_t)panelBits;
            r = outputReport(0x38, &panels, 1);
            IOLog("zeta-touch: output report 0x38 = %u: %d\n", panels, r);
        }
    }
    // `touch switch N`: there and back N times, to see whether the switch can be relied on.
    void switchTest(unsigned rounds) {
        unsigned failed = 0;
        int r = 0, answered = 0;
        for (unsigned i = 0; i < 2 * rounds; ++i)
            if (!switchMode(i & 1 ? wanted : 0, &r, &answered) && ++failed <= 8)
                IOLog("zeta-touch: switch test: switch %u failed: sent %d, answer %d, engine %#x\n", i, r, answered, spi.error_irq);
        IOLog("zeta-touch: switch test: %u switches, %u failed\n", 2 * rounds, failed);
        mode(wanted);
    }
    // Heat frames (reports 0x0a right, 0x3c left): after the body header and 9 bytes of report header, the library's HeatSection
    // at +12, {u32 size, u16, u8 one-byte cells, u8 type 8} then chunks {u32 offset, u32 count, cells}: Zeta's panels are
    // 21 x 30 sensors, one chunk of 630 whose cells start at +28 (SurfaceHeatProcessorLogic::ParseFullFrame). Also logged:
    // the first frames whole, the grid of frames whose cells move away from the panel's first frame, and the frame rate.
    static constexpr unsigned kCells = heat::kCells, kGridRows = heat::kRows, kGridCols = heat::kCols, kHeatAt = 28;
    uint8_t heatBase[2][kCells] = {};
    bool heatHaveBase[2] = {};
    unsigned heatFrames[2] = {}, heatGrids[2] = {}, heatDumps[2] = {}, heatRate[2] = {}, metaRate[2] = {}, metaDumps[2] = {};
    uint64_t heatRateStart = 0;
    // The fingers of each panel (heat::Tracker), mapped into the spanned screen: the left panel (0x3c) from x 0, the right
    // panel (0x0a) after it and the hinge gap; across a panel is the grid's rows (its short side), along it the columns.
    // zeta-touch-flip: bit 0 flips across the panels, bit 1 flips along them, bit 2 swaps the panels.
    heat::Tracker trackers[2];
    heat::Contact panelShown[2][heat::kMaxContacts];
    int panelCount[2] = {};
    uint64_t lastGrid[2] = {};
    unsigned flip = 0, hinge = 64, contactLogs = 0;
    static constexpr int kPanelWidth = 1344, kPanelHeight = 1892;
    void fingers(unsigned panel, int nfound, const heat::Contact *found) {
        const int before = panelCount[panel];
        panelCount[panel] = trackers[panel].update(found, nfound, panelShown[panel]);
        if (!before && !panelCount[panel]) return;
        int ids[heat::kMaxContacts * 2], xs[heat::kMaxContacts * 2], ys[heat::kMaxContacts * 2];
        unsigned count = 0;
        const int width = 2 * kPanelWidth + (int)hinge;
        for (unsigned p = 0; p < 2; ++p)
            for (int i = 0; i < panelCount[p] && count < 12; ++i) {
                float across = panelShown[p][i].y / heat::kActiveRow, along = panelShown[p][i].x / heat::kActiveColumn;
                if (flip & 1) across = 1 - across;
                if (flip & 2) along = 1 - along;
                const bool left = (p == 1) != ((flip & 4) != 0);
                const float px = (left ? 0 : kPanelWidth + (int)hinge) + across * (kPanelWidth - 1);
                ids[count] = (int)p * 16 + panelShown[p][i].id;
                xs[count] = (int)(px * 32767 / (width - 1));
                ys[count] = (int)(along * 32767);
                if (contactLogs < 300) {
                    ++contactLogs;
                    IOLog("zeta-touch: contact %s id %d mm %d.%02d,%d.%02d screen %d,%d\n", p ? "left" : "right", panelShown[p][i].id,
                          (int)panelShown[p][i].x, (int)(panelShown[p][i].x * 100) % 100, (int)panelShown[p][i].y, (int)(panelShown[p][i].y * 100) % 100,
                          (int)px, (int)(along * (kPanelHeight - 1)));
                }
                ++count;
            }
        if (!gScripted) publish(count, ids, xs, ys);
    }
    // Grids come only while the panel sees a touch: a panel with fingers that sends none for 80 ms has been lifted.
    void liftQuiet() {
        const uint64_t now = mach_absolute_time();
        for (unsigned p = 0; p < 2; ++p)
            if (trackers[p].count && now - lastGrid[p] > 80ull * 19200) fingers(p, 0, nullptr);
    }
    void heat(unsigned panel, size_t length) {
        // Each scan cycle also sends a metadata frame under the same report id (no 630-cell chunk), which Parser::
        // ProcessReceiveMessage reads; count both kinds.
        const bool grid = length >= kHeatAt + kCells && in[18] == 1 && in[19] == 8 && (in[24] | in[25] << 8) == kCells;
        const uint64_t now = mach_absolute_time();
        if (!heatRateStart) heatRateStart = now;
        if (now - heatRateStart >= 10ull * 19200000) {
            IOLog("zeta-touch: per 10 s: grids right %u left %u, metadata right %u left %u; interrupts %u, others' %u\n", heatRate[0], heatRate[1],
                  metaRate[0], metaRate[1], pinCame, pinStrays);
            heatRate[0] = heatRate[1] = metaRate[0] = metaRate[1] = 0;
            heatRateStart = now;
        }
        if (!grid) {
            ++metaRate[panel];
            const unsigned size = in[12] | in[13] << 8;
            if (metaDumps[panel] < 4) {++metaDumps[panel]; hex(panel ? "meta-left" : "meta-right", in, size + 12 < length ? size + 12 : length);}
            return;
        }
        if (heatDumps[panel] < 2) {++heatDumps[panel]; hex(panel ? "heat-left frame" : "heat-right frame", in, kHeatAt + kCells);}
        const uint8_t *cells = in + kHeatAt;
        ++heatFrames[panel];
        ++heatRate[panel];
        heat::Contact found[heat::kMaxContacts];
        fingers(panel, heat::detect(cells, found), found);
        lastGrid[panel] = now;
        if (!heatHaveBase[panel]) {memcpy(heatBase[panel], cells, kCells); heatHaveBase[panel] = true; return;}
        int lo = 0, hi = 0;
        unsigned loAt = 0, hiAt = 0;
        for (unsigned i = 0; i < kCells; ++i) {
            const int d = (int)cells[i] - heatBase[panel][i];
            if (d < lo) {lo = d; loAt = i;}
            if (d > hi) {hi = d; hiAt = i;}
        }
        if (hi - lo < 24 || heatGrids[panel] >= 12) return;
        ++heatGrids[panel];
        IOLog("zeta-touch: heat %s frame %u min %d at %u max %d at %u\n", panel ? "left" : "right", heatFrames[panel], lo, loAt, hi,
              hiAt);
        static const char kHex[] = "0123456789abcdef";
        char row[2 * kGridCols + 1];
        for (unsigned r = 0; r < kGridRows; ++r) {
            for (unsigned c = 0; c < kGridCols; ++c) {
                const uint8_t v = cells[r * kGridCols + c];
                row[2 * c] = kHex[v >> 4];
                row[2 * c + 1] = kHex[v & 15];
            }
            row[2 * kGridCols] = 0;
            IOLog("zeta-touch: grid %c%02u %s\n", panel ? 'L' : 'R', r, row);
        }
    }
    void listen(unsigned seconds) {
        unsigned counts[256] = {}, shown[256] = {}, pointers = 0;
        const uint64_t end = mach_absolute_time() + (uint64_t)seconds * 19200000;
        flip = bootArg("zeta-touch-flip");
        hinge = bootArg("zeta-span-hinge", 66);   // NativeLegacyDisplay spans 1344 + 66 + 1344
        if (!pinInterrupt && !pinMissed) usePinInterrupt();
        while (!seconds || mach_absolute_time() < end) {
            liftQuiet();
            if (const unsigned rounds = gSwitchTest) {gSwitchTest = 0; if (wanted) switchTest(rounds);}
            if (!waitIrq(pinInterrupt && !trackers[0].count && !trackers[1].count ? 1000 : 20)) continue;
            size_t length = 0;
            const int type = input(&length);
            if (type < 0) {IOSleep(5); continue;}
            zeta_touch_stats[3]++;
            const unsigned id = in[2];
            counts[id]++;
            // The two single-pointer touch screens (0x40, 0x42): tip bit, X and Y 0..32767.
            if (id == 0x0a || id == 0x3c) heat(id == 0x3c, length);
            if ((id == 0x40 || id == 0x42) && pointers++ < 400)
                IOLog("zeta-touch: pointer %#x tip %u x %u y %u\n", id, in[3] & 1, in[4] | in[5] << 8, in[6] | in[7] << 8);
            // Pointers instead of grids: the controller is not (or no longer, after a reset of its own) in the wanted mode.
            if ((id == 0x40 || id == 0x42) && wanted && mach_absolute_time() - lastSwitch > 19200000ull) {
                IOLog("zeta-touch: pointers instead of finger grids: switching again\n");
                mode(wanted);
                continue;
            }
            if (shown[id]++ < 3) {
                IOLog("zeta-touch: input type %d id %#x length %u (%lu read)\n", type, id, in[0] | in[1] << 8, (unsigned long)length);
                hex("input", in, length < 96 ? length : 96);
            }
        }
        for (unsigned id = 0; id < 256; ++id)
            if (counts[id]) IOLog("zeta-touch: report id %#x: %u in %u s\n", id, counts[id], seconds);
    }
};

void run(void *, wait_result_t) {
    const unsigned stage = bootArg("zeta-touch");
    // Allocated once: its default member values would need a guard variable as a function-local static.
    Touch *const touch = new Touch;
    if (!touch) {fail(1, -12, "allocate"); return;}
    zeta_touch_stats[0] = 1;
    if (!touch->map()) {fail(1, -12, "map"); return;}
    touch->snapshot("hand-off");
    if (stage < 2) return;
    zeta_touch_stats[0] = 2;
    if (!touch->enable()) {fail(2, -110, "clocks or engine identity"); return;}
    if (stage < 3) return;
    zeta_touch_stats[0] = 3;
    touch->in = static_cast<uint8_t *>(IOMalloc(kBuffer));
    touch->out = static_cast<uint8_t *>(IOMalloc(kBuffer));
    if (!touch->in || !touch->out || !touch->openBus() || !touch->handshake()) return;
    if (stage < 4) return;
    zeta_touch_stats[0] = 4;
    const bool uiInput = bootArg("zeta-touch-hid") == 1;
    touch->listen(bootArg("zeta-touch-listen", uiInput ? 1 : 30));
    IOLog("zeta-touch: listen done\n");
    if (const unsigned value = bootArg("zeta-touch-mt")) {
        touch->mode(value);
        // zeta-touch-listen2=0: keep reading (the digitizer stays live for the session).
        touch->listen(bootArg("zeta-touch-listen2", 0));
        IOLog("zeta-touch: listen after mode switch done\n");
    }
}
}  // namespace

void zeta_touch_probe(void) {
    if (!bootArg("zeta-touch")) return;
    thread_t thread;
    if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    if (const unsigned after = bootArg("zeta-swipe")) {
        if (kernel_thread_start(swipeThread, reinterpret_cast<void *>(uintptr_t(after)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
    }
}
extern "C" void zeta_touch_switch_test(unsigned rounds) { gSwitchTest = rounds; }
extern "C" void native_touch_finger(int x, int y, int x2, int y2, unsigned ms) { finger(x, y, x2, y2, ms); }
