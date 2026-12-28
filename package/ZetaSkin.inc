// SPDX-License-Identifier: BSD-2-Clause-Patent
// The phone's surface temperature and what the processors may do at it, Microsoft's rule (vendor/etc/thermal-engine.conf of the Duo 2,
// VTS-SS-*). iOS leaves this to services this phone's hardware does not feed yet, so the kernel applies it.
//
// The rule's sensor is computed: 811 parts of the thermistor beside the chip, 240 of the one at the camera, 228 of the one at the battery
// and 80 of the one at the mmWave antenna, over their sum. The antenna's belongs to the modem, which does not run: the camera's, the
// nearest to it in the frame, stands in. The thermistors hang on the PMK8350's converter (stock DT vadc@3100, qcom,spmi-adc7; channels
// 0x145, 0x144, 0x344 as SID << 8 | channel, ratiometric, 200 us to settle), read the way qcom-spmi-adc5.c's adc7_do_conversion does,
// the end of a conversion polled. The arbiter is the v5 one of spmiRead() above: this side writes through the channel at
// 0xc600000 + 0x10000 * apid of an APID that the table at 0xc40a700 gives to execution environment 0.
namespace {
constexpr uint64_t kSpmiChannels = 0x0c600000, kSpmiOwners = 0x0c40a000;
constexpr uint16_t kSkinAdc = 0x031;   // SID 0, peripheral 0x31
Window gSkinWrite, gSpmiOwner;
int gSkinRead = -1, gSkinMilli[3], gSkin = -1;   // each thermistor and the rule's value, in thousandths of a degree
unsigned gSkinErrors;

int spmiOwnApid(uint16_t ppid) {
    for (uint32_t i = 0; kSpmiApidMap + 4 * i < kSpmiCoreSize; ++i) {
        const uint32_t reg = rd32(gSpmiCore.va, kSpmiApidMap + 4 * i);
        if (reg && ((reg >> 8) & 0xfff) == ppid && !(rd32(gSpmiOwner.va, 0x700 + 4 * i) & 7)) return (int)i;
    }
    return -1;
}
bool spmiWrite(uint16_t addr, const uint8_t *in, unsigned count) {   // 1..4 bytes
    uint32_t data = 0;
    for (unsigned i = 0; i < count; ++i) data |= (uint32_t)in[i] << (8 * i);
    wr32(gSkinWrite.va, 0x10, data);
    wr32(gSkinWrite.va, 0x00, ((addr & 0xffU) << 4) | (count - 1));   // EXT_WRITEL is opcode 0
    for (unsigned t = 0; t < 1000; ++t) {
        const uint32_t status = rd32(gSkinWrite.va, 0x08);
        if (status & 0xf) return (status & 0xf) == 1;
        IODelay(1);
    }
    return false;
}
// Resistance to temperature of the 100 kOhm thermistor (stock adcmap7_100k, every fourth row: straight lines between them stay within
// 129 thousandths of a degree of the full table).
constexpr struct {uint32_t ohm; int milli;} kThermistor[] = {
    {556100, -8192}, {443480, -4096}, {355598, 0}, {286630, 4096}, {232209, 8192}, {189040, 12288}, {154622, 16384},
    {127046, 20480}, {104848, 24576}, {86897, 28672}, {72316, 32768}, {60423, 36864}, {50681, 40960}, {42670, 45056},
    {36057, 49152}, {30577, 53248}, {26020, 57344}, {22216, 61440}, {19031, 65536}, {16355, 69632}, {14099, 73728},
    {12192, 77824}, {10574, 81920}, {9197, 86016}, {8023, 90112}, {7017, 94208}, {6155, 98304}, {5412, 102400},
};
int thermistorMilli(uint32_t code) {
    if (code >= 0x4000) return -1;
    const uint32_t ohm = (uint32_t)((uint64_t)code * 100000 / (0x4000 - code));
    for (unsigned i = 1; i < sizeof kThermistor / sizeof *kThermistor; ++i) {
        const auto &a = kThermistor[i - 1], &b = kThermistor[i];
        if (ohm <= a.ohm && ohm >= b.ohm) return a.milli + (int)((uint64_t)(b.milli - a.milli) * (a.ohm - ohm) / (a.ohm - b.ohm));
    }
    return -1;
}
int readThermistor(uint8_t sid, uint8_t channel) {
    uint8_t b[4], status = 0;
    if (spmiRead(gSkinRead, 0x40, b, 1) != 1) return -1;
    b[0] = (uint8_t)((b[0] & 0xf0) | sid);
    if (!spmiWrite(0x40, b, 1) || spmiRead(gSkinRead, 0x42, b, 4) != 1) return -1;
    b[0] = (uint8_t)((b[0] & ~0x7c) | 1 << 4 | 2 << 2);   // ratiometric, calibrated by the timer, 1360 samples
    b[1] &= 0xf8; b[2] = channel; b[3] = (uint8_t)((b[3] & 0xf0) | 2);   // one reading, after 200 us
    const uint8_t go = 0x80;
    if (!spmiWrite(0x42, b, 4) || !spmiWrite(0x47, &go, 1)) return -1;
    for (unsigned t = 0; t < 100; ++t) {
        IOSleep(5);
        if (spmiRead(gSkinRead, 0x08, &status, 1) != 1 || (status & 0x80)) return -1;
        if ((status & 3) == 1) return spmiRead(gSkinRead, 0x50, b, 2) == 1 ? thermistorMilli(b[0] | (uint32_t)b[1] << 8) : -1;
    }
    return -1;
}

// The limits: what a domain (0 the four small cores, 1 the three medium, 2 the fast one, 3 the graphics chip) may run at from a
// temperature on, until it falls `clear` below it. The stock rule switches the fast core off at 47 degrees, and its work goes to the
// medium ones, at 1440 MHz then. This kernel keeps the thread that waits for the finger on the fast core, so that one runs as fast as
// they do from there on: at its slowest, 844 MHz, the screen took three times as long to answer on a warm phone.
struct SkinLimit {int from, clear, domain; uint32_t khz;};
constexpr SkinLimit kSkinLimits[] = {
    {41000, 1000, 2, 2496000}, {43000, 1000, 2, 2265600}, {45000, 1000, 2, 1900800}, {47000, 1000, 2, 1440000}, {49000, 1000, 2, 1075200}, {54000, 2000, 2, 0},
    {43000, 1000, 1, 2227200}, {45000, 1000, 1, 1881600}, {47000, 1000, 1, 1440000}, {49000, 1000, 1, 1075200}, {54000, 2000, 1, 0},
    {49000, 1000, 0, 1209600}, {54000, 2000, 0, 806400},
    {47000, 1000, 3, 540000}, {49000, 1000, 3, 0},
};
uint32_t gSkinOn;                                            // the limits in force, by their row
uint32_t gSkinKHz[4] = {~0u, ~0u, ~0u, ~0u};

void skinThread(void *, wait_result_t) {
    static constexpr struct {uint8_t sid, channel; int weight;} kSensors[3] = {{1, 0x45, 811}, {1, 0x44, 240 + 80}, {3, 0x44, 228}};
    for (unsigned round = 0;; ++round) {
        int64_t sum = 0;
        bool all = true;
        for (unsigned i = 0; i < 3; ++i) {
            int milli = readThermistor(kSensors[i].sid, kSensors[i].channel);
            if (milli <= 0) {++gSkinErrors; all = false; break;}
            gSkinMilli[i] = milli; sum += (int64_t)milli * kSensors[i].weight;
        }
        if (all) {
            const int skin = (int)(sum / (811 + 240 + 80 + 228));
            uint32_t khz[4] = {~0u, ~0u, ~0u, ~0u}, on = gSkinOn;
            for (unsigned i = 0; i < sizeof kSkinLimits / sizeof *kSkinLimits; ++i) {
                const SkinLimit &l = kSkinLimits[i];
                if (skin >= l.from) on |= 1U << i; else if (skin < l.from - l.clear) on &= ~(1U << i);
                if ((on >> i & 1) && l.khz < khz[l.domain]) khz[l.domain] = l.khz;
            }
            for (unsigned d = 0; d < 4; ++d) gSkinKHz[d] = khz[d];
            if (on != gSkinOn || !round)
                IOLog("zeta-skin: %d.%d C (chip %d, camera %d, battery %d thousandths), limits %#x\n", skin / 1000, skin / 100 % 10,
                      gSkinMilli[0], gSkinMilli[1], gSkinMilli[2], on);
            gSkinOn = on; gSkin = skin;
        } else if (gSkinErrors > 12) gSkin = -1;   // no reading any more: the chip's own limit decides again
        if (all) gSkinErrors = 0;
        IOSleep(5000);
    }
}
bool mapRange(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    return w.va;
}
void skinStart() {
    if (!gSpmiCore.va && !mapRange(gSpmiCore, kSpmiCore, kSpmiCoreSize)) return;
    if (!gSpmiObs.va && !mapRange(gSpmiObs, kSpmiObserver, 0x10000)) return;
    if ((rd32(gSpmiCore.va, 0) >> 28) != 5 || !mapRange(gSpmiOwner, kSpmiOwners, 0x4000)) return;
    gSkinRead = spmiOwnApid(kSkinAdc);
    if (gSkinRead < 0) {IOLog("zeta-skin: the converter belongs to another processor\n"); return;}
    thread_t thread = nullptr;
    if (mapRange(gSkinWrite, kSpmiChannels + 0x10000ULL * (unsigned)gSkinRead, 0x1000) &&
        kernel_thread_start(skinThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
}

// The surface's temperature in thousandths of a degree, or -1 while there is none; the limit in kHz for the graphics chip.
extern "C" int zeta_skin_milli(void) {return gSkin;}
extern "C" uint32_t zeta_skin_gpu_khz(void) {return gSkin < 0 ? ~0u : gSkinKHz[3];}
