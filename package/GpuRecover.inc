/* Part of GpuPowerProbe.cpp: a GPU that stopped is reset and goes on.
 *
 * A program's command stream can stop the command processor for good, and every program's pictures with it. Stock's answer without
 * taking the power away is the soft reset (adreno.c _soft_reset: RBBM_SW_RESET_CMD puts every GX register back to its default),
 * after the GPU's bus traffic is halted (a6xx_gmu_suspend, a6xx_halt_gbif). Then comes the same start as at boot; the GMU, the clocks
 * and the zap shader TZ has loaded stay as they are. The ring drops only the submission the GPU stopped in. */
extern "C" void native_adreno_publish_lock(bool) __attribute__((weak));
constexpr uint32_t kGbifAck = 0x3c46, kRbbmGbifHaltAck = 0x17, kCbResume = 0x08, kCbFsr = 0x58;
constexpr unsigned kRecoverTries = 3;
uint32_t gRecoveries, gRecoverFailures;
bool ackWait(uint32_t reg, uint32_t mask) {
    for (unsigned i = 0; i < 1000; ++i) {if ((gpuRd(reg) & mask) == mask) return true; IODelay(100);}
    return false;
}
bool startWords(const uint32_t *words, size_t n, unsigned ms) {
    if (gRing.restartWords(words, n)) return false;
    for (unsigned i = 0; i < ms * 10; ++i) {
        if (gRing.restartDrained()) {IODelay(100); return !gpuRd(ZETA_CP_INTERRUPT_STATUS);}
        IODelay(100);
    }
    return false;
}
// 0, or the step that failed
unsigned recoverOnce(uint32_t *copy, uint32_t *stopped, uint32_t *again, uint32_t halts[2]) {
    gpuWr(ZETA_RBBM_INT_0_MASK, 0);
    // A translation that waits for the driver would keep the bus busy: end it, and clear the context's fault.
    volatile uint32_t *smmu = reinterpret_cast<volatile uint32_t *>(gSmmuMap->getVirtualAddress());
    const uint32_t id1 = native_gpu_gmu_context.id1;
    const size_t page = (id1 >> 31) ? 0x10000 : 0x1000, bank = page << (((id1 >> 28) & 7) + 1);
    const uint32_t fsr = smmu[(bank + kCbFsr) / 4];
    if (fsr) {
        smmu[(bank + kCbFsr) / 4] = fsr;
        __asm__ volatile("dsb sy" ::: "memory");
        if (fsr >> 30 & 1) smmu[(bank + kCbResume) / 4] = 1;
    }
    gpuWr(ZETA_RBBM_GBIF_HALT, 1);
    halts[0] = ackWait(kRbbmGbifHaltAck, 1);
    gpuWr(ZETA_GBIF_HALT, 1);
    halts[1] = ackWait(kGbifAck, 1);
    gpuWr(ZETA_GBIF_HALT, 2);
    halts[1] += ackWait(kGbifAck, 2);
    gpuWr(ZETA_RBBM_SW_RESET_CMD, 1);
    gpuRd(ZETA_RBBM_SW_RESET_CMD);
    IODelay(100);
    gpuWr(ZETA_RBBM_SW_RESET_CMD, 0);
    gpuRd(ZETA_RBBM_SW_RESET_CMD);
    IODelay(100);
    a660Start();
    if (!a660PwrupList(reinterpret_cast<volatile uint32_t *>(gGpuCpu[3]), gGpuBuffers[3].bytes)) return 1;
    gpuWr(ZETA_GBIF_HALT, 0);
    gpuWr(ZETA_RBBM_GBIF_HALT, 0);
    gpuWr(ZETA_RBBM_INT_0_MASK, 0);
    if (gRing.restartBegin(copy, gGpuBuffers[1].bytes / 4)) return 2;
    gpuWr(ZETA_CP_SQE_INSTR_BASE_LO, static_cast<uint32_t>(gGpuBuffers[0].iova));
    gpuWr(ZETA_CP_SQE_INSTR_BASE_LO + 1, static_cast<uint32_t>(gGpuBuffers[0].iova >> 32));
    gpuWr(ZETA_CP_SQE_CNTL, 1);
    uint32_t init[12];
    if (!cpInitWords(init) || !startWords(init, 12, 2000)) return 3;
    uint32_t secure[2] = {};
    if (AdrenoPM4Type7(0x66, 1, &secure[0]) != AdrenoPM4Success || !startWords(secure, 2, 2000)) return 4;
    static uint32_t select[kCounterWords];
    if (const size_t n = counterWords(select)) startWords(select, n, 2000);   // the reset cleared them; without them only the counts are missing
    gpuWr(ZETA_RBBM_INT_CLEAR_CMD, 0xffffffff);
    gIrqFault = 0;
    if (gRing.restartFinish(copy, stopped, again)) return 5;
    if (gIrqAttached) gpuWr(ZETA_RBBM_INT_0_MASK, kIntMask);
    return 0;
}
bool gpuRecover(const char *why) {
    static uint32_t *copy;
    uint32_t stopped = 0, again = 0, halts[2] = {};
    unsigned failed = 0, tries = 0;
    if (!native_adreno_publish_lock || !gSmmuMap || !gGpuCpu[3] || gRecoverFailures) return false;
    native_adreno_publish_lock(true);
    if (!copy) copy = static_cast<uint32_t *>(IOMallocData(gGpuBuffers[1].bytes));
    uint32_t gx = 0;
    rd(nullptr, GPB_WIN_GPUCC, 0x100c, &gx);
    const uint64_t began = mach_absolute_time();
    if (!copy || !(gx >> 31)) failed = 9;
    else while (tries++ < kRecoverTries && (failed = recoverOnce(copy, &stopped, &again, halts))) {}
    native_adreno_publish_lock(false);
    if (failed) ++gRecoverFailures;
    else ++gRecoveries;
    IOLog("zeta-gpu-recover: %s: %s step %u tries %u in %llu us, halts %u/%u, job %u dropped, %u run again, recoveries %u\n", why,
          failed ? "FAILED at" : "done, failed", failed, tries, tickUs(mach_absolute_time() - began), halts[0], halts[1], stopped, again, gRecoveries);
    if (failed) cpState("recover");
    return !failed;
}
// "gpu reset": a reset without a need for one. "gpu hang": a command the CP does not know, for the real thing.
int recoverShell(bool hang) {
    if (!hang) {zeta_shell_line("reset %s, recoveries %u", gpuRecover("asked for") ? "done" : "FAILED", gRecoveries); return 0;}
    uint32_t words[2] = {}, fence = 0;
    if (!native_adreno_publish_lock || AdrenoPM4Type7(0x7e, 1, &words[0]) != AdrenoPM4Success) return 45;   // ENOTSUP
    native_adreno_publish_lock(true);
    const IOReturn status = gRing.submit(words, 2, &fence);
    native_adreno_publish_lock(false);
    zeta_shell_line("job %u with an unknown command: %#x", fence, static_cast<unsigned>(status));
    return 0;
}
