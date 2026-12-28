/* Part of GpuPowerProbe.cpp: the GPU's interrupt, the proof that the GPU sees the CPU's caches, where a frame's time goes, and the
 * record of a GPU that stopped.
 *
 * The interrupt and the cache proof are UniXNU-sheng's (GpuPowerProbe.cpp gpuIrq, ringIdle, coherenceProbe), with this chip's registers. */
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern "C" void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t gPhysBase, gPhysSize;
extern "C" boolean_t ml_get_interrupts_enabled(void);
extern "C" int get_preemption_level(void);
extern "C" boolean_t ml_at_interrupt_context(void);
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback,
                                      uint64_t *router) __attribute__((weak));
extern "C" void zeta_shell_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
extern "C" int (*native_adreno_dram_read32)(uint64_t physical, uint32_t *value);
extern "C" int (*native_adreno_cached_read32)(uint64_t physical, uint32_t *value);
extern "C" int (*native_adreno_line_audit)(uint64_t physical, size_t bytes, uint32_t *dirty, uint32_t *stale);
extern "C" uint64_t (*native_adreno_vm_now_us)(void);
extern "C" volatile uint64_t native_adreno_vm_phase_us[2][8];
extern "C" volatile uint64_t native_adreno_import_diag[10];
extern "C" bool native_adreno_mapping_limits(uint64_t out[8]);
extern "C" void (*native_adreno_refused)(uint32_t method, uint32_t status, uint64_t objects, uint64_t bytes);
extern "C" int proc_selfpid(void);
extern "C" unsigned int vm_page_free_count;
extern "C" void proc_selfname(char *buf, int size);
// A refused call that is not simply repeated: the log's first 200 and then every hundredth, since a lost client goes on asking.
static void gpuRefused(uint32_t method, uint32_t status, uint64_t objects, uint64_t bytes) {
    static uint32_t count;
    const uint32_t n = __atomic_fetch_add(&count, 1, __ATOMIC_RELAXED);
    if (n >= 200 && n % 100) return;
    char name[33] = {};
    proc_selfname(name, sizeof name);
    IOLog("zeta-gpu: refused call %u of %s[%d]: %08x, %llu buffers, %llu bytes asked for, %u pages free\n", method, name, proc_selfpid(), status, objects,
          bytes, vm_page_free_count);
}
extern "C" volatile uint32_t native_adreno_io_coherent, native_adreno_coherent_skips[4], native_adreno_wc_audit[6], native_adreno_wc_distrusted;
extern "C" volatile uint32_t native_adreno_pool_stats[8], native_adreno_coherence[8], native_adreno_jobs[32][8];
extern "C" volatile uint32_t native_adreno_ib_log[4][4 + 28], native_adreno_ib_log_count, native_adreno_ring_log[4][4 + 112],
    native_adreno_ring_log_count, native_adreno_method_stats[20][4];
extern "C" volatile uint64_t native_adreno_profile[11], native_adreno_cache_stats[5], native_adreno_wait_outer[4];

// ---- The interrupt: SPI 300 (lahaina-gpu.dtsi kgsl_3d0_irq) = INTID 332. The enabled set is stock's A6XX_INT_MASK (adreno_a6xx.h).
constexpr uint32_t kGpuIntId = 332, kIntCpError = 1u << 9, kIntHang = 1u << 23;
constexpr uint32_t kIntMask = 1u << 1 | 1u << 6 | 1u << 7 | 1u << 8 | kIntCpError | 1u << 13 | 1u << 14 | 1u << 15 | 1u << 20 | 1u << 22 |
                              kIntHang | 1u << 24 | 1u << 25 | 1u << 28;
volatile bool gIrqAttached;
volatile uint32_t gIrqCount, gIrqSeen, gIrqEmpty, gIrqFault;
void gpuIrq(void *) {
    // Read and clear first, so the level line drops before the EOI. A line with nothing to clear is masked; waiters then use their timeout.
    const uint32_t status = gpuRd(ZETA_RBBM_INT_0_STATUS);
    if (status) gpuWr(ZETA_RBBM_INT_CLEAR_CMD, status);
    gIrqSeen = gIrqSeen | status;
    gIrqCount = gIrqCount + 1;
    gIrqEmpty = status ? 0 : gIrqEmpty + 1;
    // A CP error stays raised until the CP is reset: once is enough to know.
    if (status & (kIntCpError | kIntHang)) {
        gIrqFault = gIrqFault | status;
        gpuWr(ZETA_RBBM_INT_0_MASK, kIntMask & ~(kIntCpError | kIntHang));
    }
    if (gIrqEmpty > 100000) gpuWr(ZETA_RBBM_INT_0_MASK, 0);
    thread_wakeup(event_t(&gIrqCount));
}
bool irqIdle() {
    if (!gIrqAttached || !ml_get_interrupts_enabled() || ml_at_interrupt_context() || get_preemption_level()) return false;
    assert_wait_timeout(event_t(&gIrqCount), THREAD_UNINT, 100, NSEC_PER_USEC);
    thread_block(THREAD_CONTINUE_NULL);
    return true;
}
void irqStart() {
    uint32_t readback = 0;
    gpuWr(ZETA_RBBM_INT_CLEAR_CMD, 0xffffffff);
    gpuWr(ZETA_RBBM_INT_0_MASK, kIntMask);
    const IOReturn status = armcpu_spi_attach ? armcpu_spi_attach(kGpuIntId, false, gpuIrq, nullptr, &readback, nullptr) : kIOReturnUnsupported;
    if (status) gpuWr(ZETA_RBBM_INT_0_MASK, 0);
    gIrqAttached = !status;
    IOLog("zeta-gpu: interrupt %u attach %#x state %#x\n", kGpuIntId, static_cast<unsigned>(status), readback);
}

// ---- One page of DRAM as it is, past the CPU's caches. A whole VM page is mapped: the pmap works in those.
struct DramPage {
    vm_offset_t base;
    const volatile uint32_t *words;
    explicit DramPage(uint64_t pa) : base(0), words(nullptr) {
        if (pa < gPhysBase || pa - gPhysBase >= gPhysSize) return;
        base = ml_io_map_unmappable(vm_offset_t(pa & ~uint64_t(PAGE_MASK)), PAGE_SIZE, 0x7 /* VM_WIMG_IO */);
        if (base) words = reinterpret_cast<const volatile uint32_t *>(base + vm_offset_t(pa & PAGE_MASK));
    }
    ~DramPage() {if (base) ml_io_unmap(base, PAGE_SIZE);}
};
int dramRead32(uint64_t pa, uint32_t *value) {
    if (pa & 3) return 1;
    DramPage page(pa);
    if (!page.words) return 1;
    *value = *page.words;
    return 0;
}
int cachedRead32(uint64_t pa, uint32_t *value) {
    if ((pa & 3) || pa < gPhysBase || pa - gPhysBase >= gPhysSize) return 1;
    const vm_offset_t va = phystokv(pa);
    if (!va) return 1;
    *value = *reinterpret_cast<volatile uint32_t *>(va);
    __asm__ volatile("dsb sy\n\tdc civac, %0\n\tdsb sy" :: "r"(va) : "memory");   // or the clean copy would later look like a dirty one
    return 0;
}

// ---- The proof (before any client). Stock's driver runs this GPU IO-coherent (adreno-gpulist.h a660: ADRENO_IOCOHERENT).
//   read:  the CPU changes a page and leaves it in its caches (counted against DRAM), the GPU copies it: the copy must be the new words;
//   write: the CPU holds a page in its caches, the GPU writes it: plain loads must return the GPU's words.
// Only both turn native_adreno_io_coherent on; memory the clients share with the GPU then needs no cache cleaning around every job.
bool gpuCopyPage(uint64_t src, uint64_t dst) {
    uint32_t words[8] = {}, fence = 0, seen = 0;
    if (AdrenoPM4Type7(0x75, 5, &words[0]) != AdrenoPM4Success || AdrenoPM4Type7(0x12, 0, &words[6]) != AdrenoPM4Success) return false;
    words[1] = 1024; words[2] = uint32_t(src); words[3] = uint32_t(src >> 32); words[4] = uint32_t(dst); words[5] = uint32_t(dst >> 32);
    if (gRing.submit(words, 7, &fence)) return false;
    const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle};
    return !gRing.wait(fence, &clock, 200000, &seen);
}
uint32_t dramMatches(uint64_t pa, uint32_t pattern, unsigned step) {
    DramPage page(pa);
    uint32_t n = 0;
    if (page.words) for (unsigned i = 0; i < 1024; i += step) n += page.words[i] == (pattern | i);
    return n;
}
void coherenceProof(NativeAdrenoVm *vm) {
    constexpr uint64_t kIova = 0x18000000;
    constexpr size_t kBytes = 4 * 4096;
    uint8_t *buf = static_cast<uint8_t *>(IOMallocAligned(kBytes, PAGE_SIZE));
    NativeAdrenoMemory mem;
    uint64_t handle = 0, phys[4] = {};
    uint32_t dirty = 0, fresh = 0, old = 0, seen = 0, written = 0, attempts = 0, stage = 0;
    IOReturn st = buf ? mem.importTask(kernel_task, uint64_t(uintptr_t(buf)), kBytes, 40, kBytes) : kIOReturnNoMemory;
    if (!st) {stage = 1; st = vm->map(&mem, 0, kIova, 3, 1, 3, &handle);}
    for (size_t j = 0; !st && j < mem.spanCount(); ++j)
        for (size_t at = 0; at < mem.spans()[j].bytes; at += 4096) phys[(mem.spans()[j].offset + at) / 4096] = mem.spans()[j].physical + at;
    if (!st && phys[0] && phys[1] && phys[2] && phys[3]) {
        stage = 2;
        volatile uint32_t *S = reinterpret_cast<volatile uint32_t *>(buf), *D = S + 1024, *R = S + 2048, *T = S + 3072;
        while (!st && dirty < 48 && attempts++ < 8) {   // the new words must still be only in the cache
            for (unsigned i = 0; i < 1024; ++i) {S[i] = 0x11110000u | i; D[i] = 0; R[i] = 0x33330000u | i; T[i] = 0x44440000u | i;}
            st = NativeAdrenoMaintainOwnedPages(buf, kBytes, NativeAdrenoCleanInvalidate);
            for (unsigned i = 0; i < 1024; ++i) S[i] = 0x22220000u | i;
            __asm__ volatile("dsb sy" ::: "memory");
            dirty = dramMatches(phys[0], 0x11110000u, 16);
        }
        if (!st && dirty >= 48 && gpuCopyPage(kIova, kIova + 4096)) {
            stage = 3;
            fresh = dramMatches(phys[1], 0x22220000u, 1);
            old = dramMatches(phys[1], 0x11110000u, 1);
            st = NativeAdrenoMaintainOwnedPages(const_cast<uint32_t *>(T), 4096, NativeAdrenoClean);
            uint32_t touch = 0;
            for (unsigned i = 0; i < 1024; ++i) touch += T[i];
            (void)touch;
            __asm__ volatile("dsb sy" ::: "memory");
            if (!st && gpuCopyPage(kIova + 8192, kIova + 12288)) {
                stage = 4;
                for (unsigned i = 0; i < 1024; ++i) seen += T[i] == (0x33330000u | i);
                written = dramMatches(phys[3], 0x33330000u, 1);
            }
        }
    }
    const bool pass = stage == 4 && dirty >= 48 && fresh == 1024 && seen == 1024;
    if (handle) (void)vm->unmap(handle);
    if (buf) (void)NativeAdrenoMaintainOwnedPages(buf, kBytes, NativeAdrenoCleanInvalidate);
    (void)mem.release();
    if (buf) IOFreeAligned(buf, kBytes);
    native_adreno_io_coherent = pass;
    IOLog("zeta-gpu: cache proof: %u of 64 lines dirty (try %u), gpu read %u new %u old, cpu saw %u of the gpu's words, dram %u, stage %u "
          "status %#x -> shared memory %s\n", dirty, attempts, fresh, old, seen, written, stage, static_cast<unsigned>(st),
          pass ? "coherent" : "cleaned by hand");
}

// ---- `gpu capture N`: the command streams of the next N jobs, as the CP will read them, kept for `gpu stream OFFSET WORDS`.
// Records: magic, job, address low and high, words, then the words. Buffers a stream calls (CP_INDIRECT_BUFFER 0x3f, CP_SET_DRAW_STATE 0x43)
// follow it, each once per job.
extern "C" void (*native_adreno_submit_hook)(NativeAdrenoVm *, uint32_t, const NativeAdrenoSubmitBuffer *, size_t);
constexpr uint32_t kStreamWords = 4u << 20, kStreamMagic = 0x57425347, kStreamSeen = 4096;
uint32_t *gStream;
uint64_t *gStreamSeen;
volatile uint32_t gStreamUsed, gStreamJobs;
unsigned gStreamSeenCount, gProgramCount;
uint64_t gPrograms[256];
volatile uint32_t gPaceWork, gPaceSleeps;
void keepProgram(NativeAdrenoVm *vm, uint64_t iova, uint32_t blocks) {   // as job ~0, once per capture
    const uint32_t words = blocks * 32;
    if (!iova || !words || words > 0x40000 || gStreamUsed + words + 5 > kStreamWords) return;
    for (unsigned i = 0; i < gProgramCount; ++i) if (gPrograms[i] == iova) return;
    if (gProgramCount == 256) return;
    uint32_t *out = gStream + gStreamUsed;
    out[0] = kStreamMagic; out[1] = ~0u; out[2] = uint32_t(iova); out[3] = uint32_t(iova >> 32); out[4] = words;
    if (vm->peekWords(iova, out + 5, words)) return;
    gPrograms[gProgramCount++] = iova;
    gStreamUsed = gStreamUsed + 5 + words;
}
void keepStream(NativeAdrenoVm *vm, uint32_t job, uint64_t iova, uint32_t words, unsigned depth) {
    if (!words || words > 0xfffff || depth > 3 || gStreamUsed + words + 5 > kStreamWords) return;
    for (unsigned i = 0; i < gStreamSeenCount; ++i) if (gStreamSeen[i] == iova) return;
    if (gStreamSeenCount == kStreamSeen) return;
    gStreamSeen[gStreamSeenCount++] = iova;
    uint32_t *out = gStream + gStreamUsed;
    out[0] = kStreamMagic; out[1] = job; out[2] = uint32_t(iova); out[3] = uint32_t(iova >> 32); out[4] = words;
    if (vm->peekWords(iova, out + 5, words)) return;
    gStreamUsed = gStreamUsed + 5 + words;
    const uint32_t *w = out + 5;
    uint32_t ps[3] = {}, cs[3] = {};   // the programs a stream names: address, size in 128 bytes (CP_CONTEXT_REG_BUNCH 0x5c)
    for (uint32_t at = 0; at < words;) {
        const uint32_t type = w[at] >> 28, count = type == 7 ? w[at] & 0x3fff : type == 4 ? w[at] & 0x7f : 0, op = w[at] >> 16 & 0x7f;
        if (type != 7 && type != 4) break;
        if (at + count >= words) break;
        if (type == 7 && op == 0x3f && count >= 3) keepStream(vm, job, uint64_t(w[at + 2]) << 32 | w[at + 1], w[at + 3] & 0xfffff, depth + 1);
        for (uint32_t i = 1; type == 7 && op == 0x5c && i + 1 <= count; i += 2) {
            const uint32_t reg = w[at + i], v = w[at + i + 1];
            if (reg == 0xa983) ps[0] = v; else if (reg == 0xa984) ps[1] = v; else if (reg == 0xab05) ps[2] = v;
            else if (reg == 0xa9b4) cs[0] = v; else if (reg == 0xa9b5) cs[1] = v; else if (reg == 0xa9bc) cs[2] = v;
        }
        if (type == 7 && op == 0x43)
            for (uint32_t i = 1; i + 2 <= count; i += 3) keepStream(vm, job, uint64_t(w[at + i + 2]) << 32 | w[at + i + 1], w[at + i] & 0xffff, depth + 1);
        at += count + 1;
    }
    keepProgram(vm, uint64_t(ps[1]) << 32 | ps[0], ps[2]);
    keepProgram(vm, uint64_t(cs[1]) << 32 | cs[0], cs[2]);
}
void streamHook(NativeAdrenoVm *vm, uint32_t job, const NativeAdrenoSubmitBuffer *buffers, size_t count) {
    gPaceWork = 1;
    if (gPaceSleeps) thread_wakeup(const_cast<uint32_t *>(&gPaceWork));
    if (!gStreamJobs) return;
    gStreamJobs = gStreamJobs - 1;
    gStreamSeenCount = 0;
    for (size_t i = 0; i < count; ++i) keepStream(vm, job, buffers[i].iova, uint32_t(buffers[i].bytes / 4), 0);
}
int streamShell(int argc, char **argv) {
    auto value = [](const char *t) {uint32_t v = 0; while (*t >= '0' && *t <= '9') v = v * 10 + uint32_t(*t++ - '0'); return v;};
    if (!strcmp(argv[1], "capture")) {
        if (!gStream) gStream = static_cast<uint32_t *>(IOMallocAligned(kStreamWords * 4, PAGE_SIZE));
        if (!gStreamSeen) gStreamSeen = static_cast<uint64_t *>(IOMallocAligned(kStreamSeen * 8, PAGE_SIZE));
        if (!gStream || !gStreamSeen) return 12;   // ENOMEM
        gStreamJobs = 0; gStreamUsed = 0; gProgramCount = 0;
        gStreamJobs = argc > 2 ? value(argv[2]) : 1;
        return 0;
    }
    if (argc < 4) {zeta_shell_line("%u words, %u jobs to come", gStreamUsed, gStreamJobs); return 0;}
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint32_t from = value(argv[2]), end = from + value(argv[3]) < gStreamUsed ? from + value(argv[3]) : gStreamUsed;
    for (uint32_t at = from; at < end; at += 36) {   // 144 bytes, 192 characters
        char line[193];
        const uint8_t *b = reinterpret_cast<const uint8_t *>(gStream + at);
        const uint32_t bytes = (end - at < 36 ? end - at : 36) * 4;
        unsigned n = 0;
        for (uint32_t i = 0; i < bytes; i += 3) {
            const uint32_t v = b[i] << 16 | (i + 1 < bytes ? b[i + 1] << 8 : 0) | (i + 2 < bytes ? b[i + 2] : 0);
            for (int s = 18; s >= 0; s -= 6) line[n++] = digits[v >> s & 63];
        }
        line[n] = 0;
        zeta_shell_line("%s", line);
    }
    return 0;
}

// ---- The GPU's speed. Stock (msm kgsl, devfreq msm-adreno-tz) raises it with the load and lowers it when the GPU rests; every step is the
// same vote to the GMU, H2F_MSG_GX_BW_PERF_VOTE with the level and its memory bandwidth (a6xx_gmu_dcvs_set). Here: while
// someone uses the phone (ZetaPace.inc) the fastest level the temperature allows as soon as a job arrives; else, every 20 ms, the slowest level
// at which the GPU would have been busy seven tenths of the time: the second hand of the Clock icon, a millisecond of work eleven times a
// second, kept it at the top for good, and with it the memory at 3196 MHz. The slowest once it had nothing to do for 300 ms.
extern "C" int zeta_hottest_deci(void);
extern "C" int zeta_skin_milli(void);
extern "C" uint32_t zeta_skin_gpu_khz(void);
extern "C" bool zeta_pace_in_use(void);
constexpr int kPaceHot = 900, kPaceCool = 800;   // 0.1 C, the hottest sensor of the chip: one level down or up a second
IOLock *gPaceLock;
unsigned gPaceLevels, gPaceNow = ~0u, gPaceCap, gPaceVotes, gPaceErrors;
int gPaceFixed = -1;
void pace(unsigned level) {
    IOLockLock(gPaceLock);
    if (level != gPaceNow) {
        uint32_t perf = 1, bw = 1, out[16], error = 0;
        size_t count = 0;
        ZetaGmuDefaultVote(gSpeedBin, level, &perf, &bw);
        const uint32_t vote[3] = {1, perf, bw};
        if (AdrenoHfiExchange(&gColdDevice.hfi, 30, vote, 3, 1000, hfiWait, out, 16, &count, &error) || error) ++gPaceErrors;
        else gPaceNow = level;
        ++gPaceVotes;
    }
    IOLockUnlock(gPaceLock);
}
void paceThread(void *, wait_result_t) {
    for (;;) {
        gPaceSleeps = 1;
        assert_wait(const_cast<uint32_t *>(&gPaceWork), THREAD_UNINT);
        if (gPaceWork) clear_wait(current_thread(), THREAD_AWAKENED);
        thread_block(THREAD_CONTINUE_NULL);
        gPaceSleeps = 0;
        uint64_t busyBefore = native_adreno_profile[8], before = mach_absolute_time();
        unsigned level = gPaceLevels - 1, pending = 0;
        for (unsigned rest = 0, n = 0; rest < 15; ++n) {
            if (n % 50 == 0) {
                const int t = zeta_hottest_deci();
                if (t > kPaceHot && gPaceCap + 1 < gPaceLevels) ++gPaceCap;
                else if (t < kPaceCool && gPaceCap) --gPaceCap;
            }
            unsigned most = gPaceCap;   // and what the surface's temperature allows (ZetaSkin.inc)
            while (most + 1 < gPaceLevels && ZetaGmuLevelKHz(gSpeedBin, most) > zeta_skin_gpu_khz()) ++most;
            const uint64_t busyNow = native_adreno_profile[8], now = mach_absolute_time();
            if (zeta_pace_in_use()) level = most;
            else if (n) {
                // A job that has not ended is not in the counter yet.
                const uint64_t busy = pending > 1 ? 1000 : (busyNow - busyBefore) * 1000 / (now - before + 1);
                const uint64_t khz = ZetaGmuLevelKHz(gSpeedBin, level) * busy / 700;
                unsigned next = gPaceLevels - 1;
                while (next > most && ZetaGmuLevelKHz(gSpeedBin, next) < khz) --next;
                level = busy > 900 ? most : next > level + 1 ? level + 1 : next;   // up at once, down in steps
            }
            if (level < most) level = most;
            busyBefore = busyNow; before = now;
            pace(gPaceFixed >= 0 ? unsigned(gPaceFixed) : level);
            IOSleep(20);
            rest = gPaceWork || gRing.completedFence() != gRing.lastSubmitted() ? 0 : rest + 1;
            pending = gRing.completedFence() != gRing.lastSubmitted() ? pending + 1 : 0;
            gPaceWork = 0;
        }
        if (gPaceFixed < 0) pace(gPaceLevels - 1);
    }
}
unsigned long long tickUs(uint64_t ticks) {return ticks * 10 / 192;}
static void allocationRefused(unsigned step);
extern "C" void (*native_adreno_alloc_failed)(unsigned step);
void paceStart() {
    native_adreno_vm_now_us = []() -> uint64_t {return tickUs(mach_absolute_time());};
    native_adreno_refused = gpuRefused;
    gPaceLevels = ZetaGmuGpuLevels(gSpeedBin);
    gPaceLock = IOLockAlloc();
    native_adreno_submit_hook = streamHook;
    native_adreno_alloc_failed = allocationRefused;
    thread_t thread = nullptr;
    if (gPaceLevels && gPaceLock && kernel_thread_start(paceThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
// `gpu clients`: every process that holds or held a connection, then every process that looked for the Metal plugin at all, whether or not
// it is on the plugin's list (NativeAdrenoMetal.clients).
struct ZetaAsker {char name[20]; uint32_t reads;};
extern "C" ZetaAsker native_adreno_metal_askers[96] __attribute__((weak));
int clientsShell() {
    zeta_shell_line("windows %u, page tables free %u of %u", NativeAdrenoGpuClientCount, NativeAdrenoGpuContextSpareTables(), unsigned(NativeAdrenoGpuTablePages));
    for (unsigned i = 0; native_adreno_client_log && i < 48; ++i) {
        const ZetaClientRecord row = native_adreno_client_log[i];
        if (row.name[0]) zeta_shell_line("%.19s: opened %u closed %u refused %u (%08x) window %d uses %u MiB", row.name, row.opens, row.closes, row.refused,
                                         row.last_refusal, row.slot == 0xff ? -1 : int(row.slot), windowPeak(row));
    }
    for (unsigned i = 0; native_adreno_metal_askers && i < 96 && native_adreno_metal_askers[i].name[0]; ++i)
        zeta_shell_line("asked: %.19s %u", native_adreno_metal_askers[i].name, native_adreno_metal_askers[i].reads);
    return 0;
}

// `gpu memory`: what the GPU's memory is used for: each client's buffers by size, the largest sums first, the last refused one, and what
// the kernel has left.
extern "C" bool native_adreno_mapping(size_t slot, uint64_t *iova, uint64_t *bytes);
extern "C" volatile uint64_t native_adreno_alloc_diag[20];
extern "C" unsigned int vm_page_free_count, vm_page_wire_count, vm_page_active_count, vm_page_inactive_count, vm_page_pages;
// The kernel's own address ranges (kmem_range, osfmk/vm/vm_kern.c): every buffer the driver makes also takes a place in one of them.
struct ZetaKernelRange {uint64_t from, to;};
extern "C" ZetaKernelRange *kmem_range(unsigned id);
extern "C" kern_return_t vm_map_region_recurse_64(vm_map_t map, uint64_t *address, uint64_t *size, uint32_t *depth, void *info, uint32_t *count);
extern "C" vm_map_t kernel_map;
struct ZetaRangeUse {uint32_t used, hole, large, entries;};   // MiB
static ZetaRangeUse rangeUse(unsigned id, uint32_t *tags) {
    const ZetaKernelRange range = *kmem_range(id);
    uint64_t used = 0, hole = 0, large = 0, last = range.from;
    uint32_t entries = 0;
    auto gap = [&](uint64_t bytes) {if (bytes > hole) hole = bytes; if (bytes >= 32u << 20) large += bytes;};
    for (uint64_t at = range.from; at < range.to;) {
        uint64_t size = 0;
        uint32_t depth = 0, info[24] = {}, count = 19;   // VM_REGION_SUBMAP_INFO_COUNT_64, version 2; user_tag is the sixth word
        if (vm_map_region_recurse_64(kernel_map, &at, &size, &depth, info, &count) != KERN_SUCCESS || at >= range.to) break;
        gap(at - last);
        used += size; ++entries;
        if (tags) tags[info[5] & 255] += uint32_t(size >> 14);
        last = at = at + size;
    }
    gap(range.to - last);
    return {uint32_t(used >> 20), uint32_t(hole >> 20), uint32_t(large >> 20), entries};
}
// What memory looked like at the first and the latest refused allocation of the driver (native_adreno_alloc_failed).
struct ZetaRefusal {uint32_t count, step, free, wired; ZetaRangeUse shared, own;};
static ZetaRefusal gRefusals[2];
static void allocationRefused(unsigned step) {
    ZetaRefusal &row = gRefusals[gRefusals[0].count ? 1 : 0];
    row = {row.count + 1, step, vm_page_free_count, vm_page_wire_count, rangeUse(6, nullptr), rangeUse(5, nullptr)};
}
static void rangeRow(unsigned id) {
    const ZetaKernelRange range = *kmem_range(id);
    if (range.from >= range.to) return;
    static uint32_t tags[256];   // 16 KiB pages by their owner's tag (osfmk/mach/vm_statistics.h)
    memset(tags, 0, sizeof(tags));
    const ZetaRangeUse use = rangeUse(id, tags);
    zeta_shell_line("kernel range %u: %llu MiB, %u used by %u entries, largest hole %u, holes of 32 MiB and more %u", id,
                    (range.to - range.from) >> 20, use.used, use.entries, use.hole, use.large);
    for (unsigned shown = 0; shown < 4; ++shown) {
        unsigned best = 0;
        for (unsigned i = 1; i < 256; ++i) if (tags[i] > tags[best]) best = i;
        if (!tags[best]) break;
        zeta_shell_line("  tag %u: %u MiB", best, tags[best] >> 6);
        tags[best] = 0;
    }
}
struct MemoryRow {uint64_t bytes; uint32_t client, count;};
int memoryShell() {
    static MemoryRow rows[600];
    uint64_t sums[32] = {}, iova = 0, bytes = 0, other = 0;
    unsigned n = 0;
    for (size_t slot = 0; native_adreno_mapping(slot, &iova, &bytes); ++slot) {
        if (!bytes) continue;
        // Client 0, the render server, has everything below 4 GiB; the others 2 GiB each (NativeAdrenoAddressSpace.h).
        const uint32_t client = iova < 1ull << 32 ? 0 : uint32_t((iova - (1ull << 32)) >> 31) + 1;
        if (client < 32) sums[client] += bytes;
        unsigned i = 0;
        while (i < n && (rows[i].bytes != bytes || rows[i].client != client)) ++i;
        if (i == n) {
            if (n == 600) {other += bytes; continue;}
            rows[n++] = {bytes, client, 0};
        }
        ++rows[i].count;
    }
    zeta_shell_line("pages of 16 KiB: %u of %u free, %u wired, %u active, %u inactive", vm_page_free_count, vm_page_pages, vm_page_wire_count,
                    vm_page_active_count, vm_page_inactive_count);
    zeta_shell_line("refused %llu, the last %08llx in step %llu: %llu bytes with %llu buffers", native_adreno_alloc_diag[1], native_adreno_alloc_diag[3],
                    native_adreno_alloc_diag[4], native_adreno_alloc_diag[6], native_adreno_alloc_diag[5]);
    uint64_t limit[8] = {};
    if (native_adreno_mapping_limits(limit)) {
        zeta_shell_line("mapped in %llu pieces of %llu; leaf tables free %u of %u", limit[0], limit[1], NativeAdrenoGpuContextSpareTables(),
                        unsigned(NativeAdrenoGpuTablePages));
        zeta_shell_line("mappings refused %llu, the last %08llx: %llu bytes in %llu pieces with %llu pieces and %llu objects", limit[2], limit[3],
                        limit[4], limit[5], limit[6], limit[7]);
    }
    volatile uint64_t *in = native_adreno_import_diag;
    zeta_shell_line("imports %llu, refused %llu: the last %08llx in step %llu, %llu bytes; the first %08llx in step %llu, %llu bytes", in[0], in[1], in[2],
                    in[3], in[4], in[6], in[7], in[8]);
    for (const ZetaRefusal &row : gRefusals)
        if (row.count) zeta_shell_line("refusal %u: step %u, %u pages free, %u wired; shared data %u used, hole %u; private %u, hole %u", row.count, row.step,
                                       row.free, row.wired, row.shared.used, row.shared.hole, row.own.used, row.own.hole);
    for (unsigned id = 1; id <= 6; ++id) rangeRow(id);   // three for pointers, I/O, private data, shared data
    for (unsigned i = 0; i < 32; ++i) if (sums[i]) zeta_shell_line("client %u: %llu MiB", i, sums[i] >> 20);
    for (unsigned shown = 0; shown < 60; ++shown) {
        MemoryRow *best = rows;
        for (unsigned i = 1; i < n; ++i) if (rows[i].bytes * rows[i].count > best->bytes * best->count) best = &rows[i];
        if (!n || !best->count) break;
        zeta_shell_line("%u: %u x %llu = %llu KiB", best->client, best->count, best->bytes, best->bytes * best->count >> 10);
        best->count = 0;
    }
    if (other) zeta_shell_line("others %llu MiB", other >> 20);
    return 0;
}

// ---- The shell's `gpu` and the log's summary.
#include "GpuRecover.inc"
constexpr int EINVAL_ = 22;
// gpu sample <ms>: which blocks work (RBBM_STATUS) and which streams the CP is in, looked at every 20 us; the commonest first
struct SampleRow {uint32_t a, b, n;};
static void countSample(SampleRow *rows, unsigned size, uint32_t a, uint32_t b) {
    for (unsigned i = 0; i < size; ++i) {
        if (rows[i].n && (rows[i].a != a || rows[i].b != b)) continue;
        rows[i].a = a; rows[i].b = b; ++rows[i].n;
        return;
    }
}
static void showSamples(SampleRow *rows, unsigned size, unsigned show, const char *kind) {
    while (show--) {
        SampleRow *best = rows;
        for (unsigned i = 1; i < size; ++i) if (rows[i].n > best->n) best = &rows[i];
        if (!best->n) return;
        zeta_shell_line("%s %08x %08x %u", kind, best->a, best->b, best->n);
        best->n = 0;
    }
}
static int sampleShell(uint32_t ms) {
    static SampleRow status[128], streams[512];
    uint32_t bits[24] = {}, busy = 0, all = 0, off = 0, gx = 0;
    bzero(status, sizeof status); bzero(streams, sizeof streams);
    if (ms > 10000) ms = 10000;
    for (uint64_t end = mach_absolute_time() + uint64_t(ms) * 19200; mach_absolute_time() < end; ++all) {
        rd(nullptr, GPB_WIN_GPUCC, 0x100c, &gx);
        if (!(gx >> 31)) {++off; IODelay(20); continue;}
        const uint32_t s = gpuRd(0x210);
        if (s & ~1u) {
            ++busy;
            for (unsigned b = 0; b < 24; ++b) bits[b] += s >> b & 1;
            countSample(status, 128, s & ~3u, 0);
            countSample(streams, 512, gpuRd(0x928), gpuRd(0x92b));
        }
        IODelay(20);
        if (!(all & 255)) IOSleep(1);
    }
    zeta_shell_line("samples %u busy %u off %u", all, busy, off);
    for (unsigned b = 0; b < 24; b += 8)
        zeta_shell_line("bits %u: %u %u %u %u %u %u %u %u", b, bits[b], bits[b + 1], bits[b + 2], bits[b + 3], bits[b + 4], bits[b + 5], bits[b + 6], bits[b + 7]);
    showSamples(status, 128, 24, "status");
    showSamples(streams, 512, 40, "stream");
    return 0;
}
// gpu trace <ms> <reg>...: up to six registers (hexadecimal) read as fast as the CPU can; a line for each change: us, values
static int traceShell(int argc, char **argv) {
    struct Row {uint32_t t, v[6];};
    static Row rows[6000];
    const int regs = argc - 3 > 6 ? 6 : argc - 3;
    uint32_t reg[6] = {}, gx = 0, n = 0, looks = 0, ms = 0;
    for (const char *s = argv[2]; *s >= '0' && *s <= '9'; ++s) ms = ms * 10 + uint32_t(*s - '0');
    for (int i = 0; i < regs; ++i) {
        for (const char *s = argv[3 + i]; *s; ++s) reg[i] = reg[i] << 4 | (uint32_t(*s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10) & 15);
        if (reg[i] >= 0x10000) return EINVAL_;
    }
    if (ms > 5000) ms = 5000;
    rd(nullptr, GPB_WIN_GPUCC, 0x100c, &gx);
    if (!(gx >> 31)) {zeta_shell_line("gx off"); return EINVAL_;}
    const uint64_t start = mach_absolute_time(), end = start + uint64_t(ms) * 19200;
    while (!(gpuRd(0x210) & ~1u) && mach_absolute_time() < end) IODelay(5);   // from the first work on
    for (uint64_t now; n < 6000 && (now = mach_absolute_time()) < end; ++looks) {
        Row r = {uint32_t(now - start), {}};
        for (int i = 0; i < regs; ++i) r.v[i] = gpuRd(reg[i]);
        if (!n || memcmp(r.v, rows[n - 1].v, sizeof r.v)) rows[n++] = r;
    }
    zeta_shell_line("looks %u rows %u", looks, n);
    for (uint32_t i = 0; i < n; ++i)
        zeta_shell_line("%u %x %x %x %x %x %x", rows[i].t * 5 / 96, rows[i].v[0], rows[i].v[1], rows[i].v[2], rows[i].v[3], rows[i].v[4], rows[i].v[5]);
    return 0;
}
extern "C" int zeta_gpu_shell(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "sample")) {
        uint32_t ms = 0;
        for (const char *s = argv[2]; *s >= '0' && *s <= '9'; ++s) ms = ms * 10 + uint32_t(*s - '0');
        return sampleShell(ms);
    }
    if (argc >= 4 && !strcmp(argv[1], "trace")) return traceShell(argc, argv);
    if (argc == 2 && (!strcmp(argv[1], "reset") || !strcmp(argv[1], "hang"))) return recoverShell(argv[1][0] == 'h');
    if (argc >= 2 && (!strcmp(argv[1], "capture") || !strcmp(argv[1], "stream"))) return streamShell(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "clients")) return clientsShell();
    if (argc >= 2 && !strcmp(argv[1], "memory")) return memoryShell();
    if (argc >= 3 && (!strcmp(argv[1], "rd") || (!strcmp(argv[1], "wr") && argc == 4))) {   // through the driver's own window
        auto hex = [](const char *s) {uint32_t v = 0; for (; *s; ++s) v = v << 4 | uint32_t(*s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10) & 15; return v;};
        uint32_t reg = hex(argv[2]), n = argc == 4 ? hex(argv[3]) : 1, gx = 0;
        rd(nullptr, GPB_WIN_GPUCC, 0x100c, &gx);
        if (!(gx >> 31) || reg >= 0x10000) {zeta_shell_line("gx off or no such register"); return EINVAL_;}
        if (argv[1][0] == 'w') {
            uint32_t busy = gpuRd(0x210);   // RBBM_STATUS: a write while it works can reset the phone
            if (busy & ~1u) {zeta_shell_line("the GPU is working (%08x)", busy); return 16;}
            gpuWr(reg, n);
            return 0;
        }
        for (uint32_t i = 0; i < n && i < 256 && reg + i < 0x10000; i += 4)
            zeta_shell_line("%05x %08x %08x %08x %08x", reg + i, gpuRd(reg + i), gpuRd(reg + i + 1), gpuRd(reg + i + 2), gpuRd(reg + i + 3));
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "actlr") && gSmmuMap) {
        const uint32_t value = !strcmp(argv[2], "stock") ? kStockActlr : 0x3;
        smmuActlr(value);
        zeta_shell_line("actlr %#x", value);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "level")) {gPaceFixed = argv[2][0] >= '0' && argv[2][0] <= '9' ? argv[2][0] - '0' : -1; gPaceWork = 1; thread_wakeup(const_cast<uint32_t *>(&gPaceWork));}
    zeta_shell_line("speed level %u of %u (0 fastest) cap %u fixed %d votes %u errors %u hottest %d surface %d", gPaceNow, gPaceLevels, gPaceCap, gPaceFixed, gPaceVotes, gPaceErrors, zeta_hottest_deci(), zeta_skin_milli());
    uint64_t p[11];
    for (unsigned i = 0; i < 11; ++i) p[i] = native_adreno_profile[i];
    const uint64_t n = p[0] ? p[0] : 1, d = p[5] ? p[5] : 1, g = p[7] ? p[7] : 1;
    zeta_shell_line("jobs %llu submit us %llu (pages %llu clean %llu tlb %llu) after %llu", p[0], tickUs(p[4]) / n, tickUs(p[1]) / n, tickUs(p[2]) / n,
                    tickUs(p[3]) / n, tickUs(p[6]) / d);
    zeta_shell_line("gpu jobs %llu us %llu longest %llu queued %llu busy total ms %llu now %llu", p[7], tickUs(p[8]) / g, tickUs(p[9]),
                    tickUs(p[10]) / g, tickUs(p[8]) / 1000, tickUs(mach_absolute_time()) / 1000);
    zeta_shell_line("cache ms %llu MB %llu calls %llu; pages combined %llu; coherent %u skips %u %u %u %u; interrupts %u seen %08x fault %08x",
                    tickUs(native_adreno_cache_stats[0]) / 1000, native_adreno_cache_stats[1] >> 20, native_adreno_cache_stats[3],
                    native_adreno_cache_stats[4], native_adreno_io_coherent, native_adreno_coherent_skips[0], native_adreno_coherent_skips[1],
                    native_adreno_coherent_skips[2], native_adreno_coherent_skips[3], gIrqCount, gIrqSeen, gIrqFault);
    zeta_shell_line("first word seen by cache/dram/after differs %u of %u; audit %u jobs %u lines %u dirty %u stale; distrust %u; pool %u of %u MiB; "
                    "waits %llu total ms %llu", native_adreno_coherence[4], native_adreno_coherence[0], native_adreno_wc_audit[0],
                    native_adreno_wc_audit[1], native_adreno_wc_audit[2], native_adreno_wc_audit[3], native_adreno_wc_distrusted,
                    native_adreno_pool_stats[3], native_adreno_pool_stats[0], native_adreno_wait_outer[0], native_adreno_wait_outer[1] / 1000);
    static const char *const kPhase[2] = {"map", "unmap"};   // count; checks, page tables' audit, cache, tables, list; slowest; bytes
    for (unsigned i = 0; i < 2; ++i) {
        volatile uint64_t *v = native_adreno_vm_phase_us[i];
        zeta_shell_line("%s %llu: checks %llu audit %llu cache %llu tables %llu list %llu ms, slowest %llu us, %llu MB", kPhase[i], v[0], v[5] / 1000, v[1] / 1000,
                        v[2] / 1000, v[3] / 1000, v[4] / 1000, v[6], v[7] >> 20);
    }
    for (unsigned m = 0; m < 20; ++m)
        if (native_adreno_method_stats[m][0])
            zeta_shell_line("call %u: %u times, %u failed (last %08x), %u ms", m, native_adreno_method_stats[m][0], native_adreno_method_stats[m][1],
                            native_adreno_method_stats[m][2], native_adreno_method_stats[m][3] / 1000);
    for (unsigned i = 0; i < 32; ++i) {
        const volatile uint32_t *j = native_adreno_jobs[i];
        if (j[0]) zeta_shell_line("job %u client %u buffers %u first %u bytes: submit %u queued %u gpu %u after %u us", j[0], j[6] >> 4, j[7], j[1], j[2],
                                  j[3], j[4], j[5]);
    }
    return 0;
}

// ---- A GPU that stopped: what the CP was reading, as the CPU's caches and as DRAM hold it, and what the CP itself had fetched (ROQ).
// adreno_a6xx.c a6xx_cp_hw_err_callback for the opcode; the ROQ window as adreno_a6xx_snapshot.c reads it.
enum : uint32_t {kIb1Base = 0x928, kIb1Rem = 0x92a, kIb2Base = 0x92b, kIb2Rem = 0x92d, kRoqAddr = 0x90c, kRoqData = 0x90d};
void wordsAt(NativeAdrenoVm *vm, const char *what, uint64_t iova, unsigned count) {
    for (unsigned at = 0; at < count; at += 4) {
        uint32_t c[4], d[4];
        for (unsigned i = 0; i < 4; ++i) (void)vm->sampleWord(iova + 4 * (at + i), &c[i], &d[i]);
        const bool same = !memcmp(c, d, sizeof c);
        IOLog("zeta-gpu-stop: %s %llx: %08x %08x %08x %08x%s\n", what, static_cast<unsigned long long>(iova + 4 * at), d[0], d[1], d[2], d[3],
              same ? "" : " DRAM");
        if (!same) IOLog("zeta-gpu-stop: %s %llx: %08x %08x %08x %08x CACHE\n", what, static_cast<unsigned long long>(iova + 4 * at), c[0], c[1],
                         c[2], c[3]);
    }
}
void stopRecord(NativeAdrenoVm *vm, uint32_t cpInt) {
    gpuWr(ZETA_CP_SQE_STAT_ADDR, 1);
    const uint32_t opcode = gpuRd(ZETA_CP_SQE_STAT_DATA);
    const uint64_t ib1 = uint64_t(gpuRd(kIb1Base + 1)) << 32 | gpuRd(kIb1Base), ib2 = uint64_t(gpuRd(kIb2Base + 1)) << 32 | gpuRd(kIb2Base);
    const uint32_t rem1 = gpuRd(kIb1Rem) & 0xfffff, rem2 = gpuRd(kIb2Rem) & 0xfffff;
    IOLog("zeta-gpu-stop: cp-int %08x opcode %08x ib1 %llx rem %u ib2 %llx rem %u rb %x/%x fences %u of %u irq %08x coherent %u distrust %u\n", cpInt,
          opcode, static_cast<unsigned long long>(ib1), rem1, static_cast<unsigned long long>(ib2), rem2, gpuRd(ZETA_CP_RB_RPTR),
          gpuRd(ZETA_CP_RB_WPTR), gRing.completedFence(), gRing.lastSubmitted(), gIrqFault, native_adreno_io_coherent, native_adreno_wc_distrusted);
    static uint32_t roq[1024];
    gpuWr(kRoqAddr, 0);
    for (auto &w : roq) w = gpuRd(kRoqData);
    // The first buffer's size is in the driver's log; the second's in the packet that called it, somewhere before the CP's place in the first.
    uint32_t size1 = 0, size2 = 0;
    for (const auto &l : native_adreno_ib_log) if ((uint64_t(l[2]) << 32 | l[1]) == ib1) size1 = l[3] / 4;
    const uint32_t place1 = size1 > rem1 ? size1 - rem1 : 0;
    for (uint32_t at = place1 > 4096 ? place1 - 4096 : 0; at < place1 + 8 && size1; ++at) {
        uint32_t w[4] = {};
        if (vm->peekWords(ib1 + 4 * at, w, 4)) break;
        if (w[1] == uint32_t(ib2) && w[2] == uint32_t(ib2 >> 32) && (w[0] >> 28) == 7 && w[3] < 0x100000) size2 = w[3] & 0xfffff;
    }
    const uint32_t place2 = size2 > rem2 ? size2 - rem2 : 0;
    IOLog("zeta-gpu-stop: ib1 size %u place %u, ib2 size %u place %u\n", size1, place1, size2, place2);
    if (ib1) wordsAt(vm, "ib1", (ib1 + 4 * (place1 > 48 ? place1 - 48 : 0)) & ~15ull, 80);
    if (ib2) wordsAt(vm, "ib2", (ib2 + 4 * (place2 > 48 ? place2 - 48 : 0)) & ~15ull, 80);
    for (unsigned at = 0; at < 1024; at += 8) {
        IOLog("zeta-gpu-stop: roq %03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", at, roq[at], roq[at + 1], roq[at + 2], roq[at + 3], roq[at + 4],
              roq[at + 5], roq[at + 6], roq[at + 7]);
        if (!(at & 127)) IOSleep(20);
    }
    for (const auto &l : native_adreno_ring_log)
        for (unsigned at = 0; at < l[3] && at < 48; at += 8)
            IOLog("zeta-gpu-stop: job %u ring %x: %08x %08x %08x %08x %08x %08x %08x %08x\n", l[0], l[1] + at, l[4 + at], l[5 + at], l[6 + at], l[7 + at],
                  l[8 + at], l[9 + at], l[10 + at], l[11 + at]);
}
// From the heartbeat, every 250 ms: the record once, a summary every 15 s.
void gpuWatch(NativeAdrenoVm *vm, unsigned beat, uint32_t cpInt, uint32_t rptr, uint32_t wptr) {
    static uint32_t recorded, stuckAt = ~0u, stuckFor;
    if (rptr != wptr && rptr == stuckAt) ++stuckFor;
    else {stuckAt = rptr; stuckFor = 0;}
    // Stock gives a job 2 s (kgsl_drawobj_timeout). The first stops are written down in full.
    if (vm && rptr != wptr && (cpInt || gIrqFault || stuckFor >= 8) && !gRecoverFailures) {
        if (recorded++ < 2) stopRecord(vm, cpInt);
        gpuRecover(cpInt || gIrqFault ? "the command processor stopped" : "no progress for 2 s");
        stuckFor = 0;
    }
    if (beat % 60) return;
    static uint64_t last[11];
    uint64_t d[11];
    for (unsigned i = 0; i < 11; ++i) {const uint64_t v = native_adreno_profile[i]; d[i] = v - last[i]; last[i] = v;}
    if (!d[0]) return;
    IOLog("zeta-gpu: %llu jobs: submit %llu us (pages %llu clean %llu tlb %llu), after %llu us, on the gpu %llu us (longest ever %llu), queued %llu us\n",
          d[0], tickUs(d[4]) / d[0], tickUs(d[1]) / d[0], tickUs(d[2]) / d[0], tickUs(d[3]) / d[0], tickUs(d[6]) / (d[5] ? d[5] : 1),
          tickUs(d[8]) / (d[7] ? d[7] : 1), tickUs(last[9]), tickUs(d[10]) / (d[7] ? d[7] : 1));
}
