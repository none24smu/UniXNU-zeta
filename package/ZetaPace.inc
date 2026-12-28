// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by CpuFreqProbe.cpp. The clock speed governor: how fast each cluster and the shared cache run, up to what the voted cap, the
// chip's temperature and the surface's allow (gThermalLevel). Running everything at its highest speed for good kept the phone at 47 degrees
// on a table, where the stock limits (ZetaSkin.inc) already slow the fast core down before a finger touches the screen.
//   - From a touch, a key or the start of the phone on, for a while: every 8 ms as fast as the busiest core of the cluster needs with a
//     quarter to spare, at once to the top when one is busy nearly throughout, never below kUsedFloor. Everything at its top for as long
//     (`pace top`, as this did before) heats the surface from 41 to 45 degrees within half a minute, where the stock limits
//     (ZetaSkin.inc) take a third of the fast core's speed away.
//   - Else every 40 ms: the slowest level at which the busiest core of the cluster would have been busy four fifths of the time (schedutil's
//     rule); a core busy nearly throughout says nothing about how much it wants, so its cluster goes to the top at once.
//   - The cache follows the fastest cluster, as the stock interconnect's CPU latency map does.
//   - The memory and the way to it (LLCC) follow the fastest cluster too (memoryPace). The boot loader asks for 1708 MHz and nobody took that
//     back: the memory never ran slower, and never rested. The GPU asks for its own share through its controller (GpuWatch.inc).
// `zeta-pace=0` leaves everything at the highest allowed speed.
extern "C" uint64_t zeta_processor_idle_time(unsigned cpu);
extern "C" char zeta_pace_row[192];
char zeta_pace_row[192];

namespace {
constexpr uint64_t kTicksMs = 19200;               // of mach_absolute_time
constexpr unsigned kPaceMs = 40, kUsedMs = 8;
constexpr uint32_t kUsedFloor[3] = {1190400, 1440000, 1804800};
volatile unsigned gPacePolicy = 1;                 // in use: 0 everything at its top, 1 by load
constexpr unsigned kFirstCpu[4] = {0, 4, 7, 8};    // of each domain
volatile uint64_t gBoostUntil;
int gPaceLevel[3] = {-1, -1, -1};                  // what each domain runs at; -1: the governor does not run
int gPaceL3 = -1;
unsigned gPaceBusy[3];                             // per mille of the busiest core
uint64_t gPaceTime[3][2];                          // ticks at the top, and in all
thread_t gPaceThread;
Window gRsc, gMccc;
uint64_t gMemorySince;
unsigned gMemoryMHz, gMemoryErrors;                // what this processor asks for now

// One set of requests to RPMh through this processor's second set for immediate ones (lahaina.dtsi apps_rsc: two; the first serves the
// supplies, ZetaAdspPlatform.inc), as rpmh-rsc.c sends them: each is waited for.
bool rpmhAsk(const uint32_t (*ask)[2], unsigned count) {
    constexpr uint32_t kIrqClear = 0xd08, kSet = 0xd00 + 672, kWait = kSet + 0x10, kControl = kSet + 0x14,
                       kIdle = kSet + 0x18, kEnable = kSet + 0x1c, kCommand = kSet + 0x30, kBit = 1U << 1;
    const vm_offset_t va = gRsc.va;
    if (!rd32(va, kIdle)) return false;
    wr32(va, kIrqClear, kBit);
    for (unsigned i = 0; i < count; ++i) {
        wr32(va, kCommand + 20 * i, 8U | 1U << 8 | 1U << 16);
        wr32(va, kCommand + 20 * i + 4, ask[i][0]);
        wr32(va, kCommand + 20 * i + 8, ask[i][1]);
    }
    wr32(va, kWait, (1U << count) - 1);
    wr32(va, kEnable, (1U << count) - 1);
    const uint32_t control = rd32(va, kControl) & ~(1U << 24 | 1U << 16);
    wr32(va, kControl, control);
    wr32(va, kControl, control | 1U << 16);
    wr32(va, kControl, control | 1U << 16 | 1U << 24);
    // The set's own done bit only shows with its interrupt on (the boot loader has the first set's on): each command tells of itself.
    bool done = false;
    for (unsigned i = 0; i < 400 && !done; ++i) {
        IODelay(i < 100 ? 5 : 50);
        done = true;
        for (unsigned c = 0; c < count; ++c) if (!(rd32(va, kCommand + 20 * c + 12) & 1U << 16)) done = false;
    }
    wr32(va, kIrqClear, kBit);
    wr32(va, kControl, control);
    wr32(va, kEnable, 0);
    return done;
}
// The stock tables of the fast cores' memory latency monitor (lahaina.dtsi cpu4-llcc-ddr-latmon ddr5-map, cpu4-cpu-llcc-latmon): MHz of the
// fastest cluster, of the memory (4 bytes wide) and of the way to the LLCC (16 bytes). In use never less than the boot loader's 1708.
void memoryPace(uint32_t fastestKHz, bool used) {
    static const uint16_t map[][3] = {{300, 200, 150}, {672, 451, 300}, {902, 547, 466}, {1017, 768, 466}, {1804, 1555, 806}, {2304, 2092, 933},
                                      {2400, 3196, 1000}};
    if (gMemoryErrors >= 4) return;
    unsigned i = 0;
    while (i + 1 < sizeof map / sizeof map[0] && fastestKHz / 1000 > map[i][0]) ++i;
    unsigned mhz = map[i][1], way = map[i][2];
    if (used && mhz < 1708) {mhz = 1708; way = 933;}
    if (mhz == gMemoryMHz) return;
    if (!gRsc.va && !mapRange(gRsc, 0x18220000, 0x1000)) {gMemoryErrors = 4; return;}
    if (!gMccc.va) mapRange(gMccc, 0x90ba000, 0x1000);
    // BCM_TCS_CMD(commit, valid, average, peak) for MC0 and SH0: KB/s by the command database's width and unit (icc-rpmh.c, bcm-voter.c).
    const uint64_t memory = (uint64_t)mhz * 4 * 1000000 / 1024, path = (uint64_t)way * 16 * 1000000 / 1024;
    const uint32_t ask[2][2] = {{0x50000, 3U << 29 | 1U << 14 | (uint32_t)(memory * 16 / 4 * 1000 / 3200000)},
                                {0x50004, 3U << 29 | 1U << 14 | (uint32_t)(path * 64 / 16 * 1000 / 4200000)}};
    if (rpmhAsk(ask, 2)) gMemoryMHz = mhz;
    else {++gMemoryErrors; IOLog("zeta-pace: RPMh did not take %u MHz for the memory\n", mhz);}
}

uint32_t levelKHz(const Window &w, int level) {return level < 0 ? 0 : lutKHz(rd32(w.va, kRegFreqLut + (uint32_t)level * 4));}
// The slowest level of at least khz, up to most.
int levelFor(const Window &w, uint32_t khz, int most) {
    for (int i = 0; i < most; ++i) if (levelKHz(w, i) >= khz) return i;
    return most;
}
// The top a domain may run at now (gLock held).
int allowed(unsigned d) {return gThermalLevel[d] >= 0 ? gThermalLevel[d] : gDomain[d].voted;}
void applyPace(unsigned d, int level) {
    if (gPaceLevel[d] == level) return;
    setLevel(d, level);
    gPaceLevel[d] = level;
}
void paceL3(uint32_t fastest) {
    if (!gL3.va || gL3.voted < 0) return;
    const int level = levelFor(gL3, fastest / 100 * 65, gL3.voted);
    if (level == gPaceL3) return;
    wr32(gL3.va, kRegL3Vote, (uint32_t)level);
    gPaceL3 = level;
}
void paceTop() {
    uint32_t fastest = 0;
    for (unsigned d = 0; d < 3; ++d) {
        if (gDomain[d].voted < 0) continue;
        applyPace(d, allowed(d));
    }
    fastest = gDomain[2].votedKHz > gDomain[1].votedKHz ? gDomain[2].votedKHz : gDomain[1].votedKHz;
    paceL3(fastest * 2);   // the highest one voted
}
// A core busy throughout for seconds while nobody uses the phone is a program running wild: which one, for the log.
extern "C" int zeta_core_who(unsigned core, char *text, unsigned long size) __attribute__((weak_import));
void nameHog(unsigned core) {
    char text[160];
    if (zeta_core_who && zeta_core_who(core, text, sizeof text)) IOLog("zeta-pace: core %u is busy throughout at rest: %s\n", core, text);
}
void paceThread(void *, wait_result_t) {
    uint64_t idle[8] = {}, last = 0, memoryDown = 0;
    uint32_t held[3] = {};
    unsigned hog[8] = {};
    for (;;) {
        const uint64_t now = mach_absolute_time(), span = now - last;
        unsigned busiest[3] = {};
        for (unsigned d = 0; d < 3; ++d)
            for (unsigned c = kFirstCpu[d]; c < kFirstCpu[d + 1]; ++c) {
                const uint64_t total = zeta_processor_idle_time(c), idled = total - idle[c];
                idle[c] = total;
                const unsigned busy = idled >= span ? 0 : (unsigned)((span - idled) * 1000 / span);
                if (busy > busiest[d]) busiest[d] = busy;
                if (busy < 950 || now < gBoostUntil) hog[c] = 0;
                else if (++hog[c] % 256 == 64) nameHog(c);   // after 2.5 seconds, then every ten
            }
        last = now;
        IOLockLock(gLock);
        const bool used = now < gBoostUntil;
        uint32_t fastest = 0;
        if (used && gPacePolicy) {
            for (unsigned d = 0; d < 3; ++d) {
                Window &w = gDomain[d];
                if (w.voted < 0) continue;
                const int most = allowed(d);
                const uint32_t khz = levelKHz(w, gPaceLevel[d] < 0 ? most : gPaceLevel[d]);
                uint32_t want = (uint32_t)((uint64_t)khz * busiest[d] / 800);
                held[d] -= held[d] / 8;                     // down slowly: a picture's work comes once in 11 ms
                if (want > held[d]) held[d] = want;
                want = held[d] > kUsedFloor[d] ? held[d] : kUsedFloor[d];
                const int level = busiest[d] >= 900 ? most : levelFor(w, want, most);
                if (busiest[d] >= 900) held[d] = levelKHz(w, most);
                applyPace(d, level);
                if (levelKHz(w, level) > fastest) fastest = levelKHz(w, level);
            }
            paceL3(fastest);
        } else if (used) {
            paceTop();
            fastest = levelKHz(gDomain[1], gPaceLevel[1]) > levelKHz(gDomain[2], gPaceLevel[2]) ? levelKHz(gDomain[1], gPaceLevel[1])
                                                                                               : levelKHz(gDomain[2], gPaceLevel[2]);
        } else {
            for (unsigned d = 0; d < 3; ++d) {
                Window &w = gDomain[d];
                if (w.voted < 0) continue;
                const int most = allowed(d);
                const uint32_t khz = levelKHz(w, gPaceLevel[d] < 0 ? most : gPaceLevel[d]);
                int level = busiest[d] >= 900 ? most : levelFor(w, (uint32_t)((uint64_t)khz * busiest[d] / 800), most);
                if (level < gPaceLevel[d] - 3) level = gPaceLevel[d] - 3;   // down in steps: work comes in bursts
                applyPace(d, level);
                if (levelKHz(w, level) > fastest) fastest = levelKHz(w, level);
            }
            paceL3(fastest);
        }
        for (unsigned d = 0; d < 3; ++d) {
            gPaceBusy[d] = busiest[d];
            gPaceTime[d][1]++;
            if (gPaceLevel[d] == allowed(d)) gPaceTime[d][0]++;
        }
        IOLockUnlock(gLock);
        // The memory comes down only after a tenth of a second at a lower speed: each change stops all traffic for a moment.
        if (fastest >= memoryDown || !used) memoryPace(fastest, used);
        else if (now > gMemorySince + 100 * kTicksMs) memoryPace(fastest, used);
        if (fastest >= memoryDown || !used || now > gMemorySince + 100 * kTicksMs) {memoryDown = fastest; gMemorySince = now;}
        IOSleep(used && gPacePolicy ? kUsedMs : kPaceMs);
    }
}
void paceStart() {
    unsigned on = 1;
    PE_parse_boot_argn("zeta-pace", &on, sizeof on);
    if (!on || gMode < 3 || gPaceThread) return;
    gBoostUntil = mach_absolute_time() + 150000 * kTicksMs;   // the start of the phone
    if (kernel_thread_start(paceThread, nullptr, &gPaceThread) == KERN_SUCCESS) thread_deallocate(gPaceThread);
}
}

// Someone uses the phone: everything at its highest allowed speed for `ms` more. Called for every touch report, so it only writes when the
// governor had slowed something down.
extern "C" void zeta_pace_boost(unsigned ms) {
    if (!gPaceThread || !gLock) return;
    const uint64_t now = mach_absolute_time(), until = now + ms * kTicksMs;
    const bool running = now < gBoostUntil;
    if (until > gBoostUntil) gBoostUntil = until;
    if (running) return;
    IOLockLock(gLock);
    paceTop();
    IOLockUnlock(gLock);
}
// What `pace top|load` of the shell sets; answers what it was.
extern "C" unsigned zeta_pace_policy(int policy) {
    const unsigned was = gPacePolicy;
    if (policy >= 0) gPacePolicy = (unsigned)policy;
    return was;
}
extern "C" bool zeta_pace_in_use(void) {return !gPaceThread || mach_absolute_time() < gBoostUntil;}
extern "C" const char *zeta_pace_state(void) {
    if (!gPaceThread) return "the governor is off";
    snprintf(zeta_pace_row, sizeof zeta_pace_row, "MHz %u/%u/%u L3 %u memory %u (asked %u), busy %u/%u/%u per mille, at the top %llu/%llu/%llu %%%s",
             levelKHz(gDomain[0], gPaceLevel[0]) / 1000, levelKHz(gDomain[1], gPaceLevel[1]) / 1000, levelKHz(gDomain[2], gPaceLevel[2]) / 1000,
             gL3.va ? levelKHz(gL3, gPaceL3) / 1000 : 0, gMccc.va ? 1000000 / (rd32(gMccc.va, 0x50) | 1) : 0, gMemoryMHz, gPaceBusy[0], gPaceBusy[1], gPaceBusy[2], gPaceTime[0][0] * 100 / (gPaceTime[0][1] + 1),
             gPaceTime[1][0] * 100 / (gPaceTime[1][1] + 1), gPaceTime[2][0] * 100 / (gPaceTime[2][1] + 1),
             mach_absolute_time() < gBoostUntil ? ", in use" : "");
    return zeta_pace_row;
}
