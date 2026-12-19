/* Part of hakios.wifi_pcie.c: bringing the controller up: tunable state, register helpers, quiesce, platform and inspection (included in order). */
void hakios_qmi_vs4_record(int cal, int cdl, int ini, int cfg, int mission)
{
	vs4[0] = cal;
	vs4[1] = cdl;
	vs4[2] = ini;
	vs4[3] = cfg;
	vs4[4] = mission;
}	/* where in the radio pool the M3 image goes */	/* ask for the wlan mode after the copy engines */
static unsigned wifi_bdf_elf;
static unsigned wifi_skip_bdf;
/* wifi_a24: also write the original board's 0xfd100000 into MHI register 0xa24 */
static unsigned wifi_a24;
static unsigned wifi_qdss;                      /* wifi_qdss: ask for the radio's own trace */
static unsigned wifi_qdss_at = 0xa2300000u;     /* wifi_qdss_at: where the trace buffer sits (pool IOVA) */
static unsigned wifi_qdss_size = 0x100000u;     /* wifi_qdss_size: and how big it is */
static int qdss_asked;
static vm_offset_t qdss_memory;                 /* the buffer the radio traces into, and where ... */
static uint64_t qdss_iova;                      /* ... it is on the bus (an address it may write) */
static unsigned qdss_bytes;
static void qmi_athdiag_read(uint32_t node, uint32_t to_port, uint32_t offset, uint32_t type, uint32_t length);
static void qmi_qdss_ask(uint32_t node, uint32_t to_port);
static void qmi_qdss_dump(void);
static unsigned wifi_cal_done = 1;
static bool qmi_second_boot;
static unsigned wifi_ind_extra = 1;
static unsigned wifi_revive;
static unsigned wifi_bdf_fixed;
static unsigned wifi_bdf_support = 1;
static unsigned wifi_ctxdump;
static unsigned wifi_skip_cap;
static unsigned wifi_skip_m3;
static unsigned wifi_dump_pool;
static unsigned wifi_board_chunk;
static unsigned wifi_txn_skip;
/* wifi_mem_align: round the addresses in a memory reply down to this boundary */
static unsigned wifi_mem_align;
/* wifi_mem_build: answer with a reply we compose, inside the window we mapped */
static unsigned wifi_mem_build;
/* wifi_mem_shift: undo the eight bit shift in the sizes of a memory reply */
static unsigned wifi_mem_shift;
/* wifi_mem_type: the type field to write into each segment of a memory reply */
static unsigned wifi_mem_type;
static unsigned wifi_board_type;
static unsigned wifi_board_strip;
static unsigned wifi_m3_info;
/* list the TLVs of the long QMI frames so we can compare shapes */
static unsigned wifi_tlv_report;
/* keep the file id the radio asked for instead of rewriting it to 0 */
static unsigned board_file_id_keep;
static unsigned wifi_skip_regdb;
static unsigned wifi_noregdb;
static unsigned wifi_noboard;
static unsigned wifi_ping;
static unsigned wifi_board_pace = 20;
static unsigned wifi_board_elf;
static unsigned board_total_constant;
static unsigned board_repeat_first;
static unsigned wifi_board_end;
static unsigned wifi_board_cap;   /* hand ath11k only this many bytes of board data */   /* tell ath11k to cut the board file short */   /* 1: claim the fourth piece is the last one */ /* 1: send the same first piece over and over */ /* 1: keep total_size at the size of the whole file */
static unsigned board_file_total; /* 1: hand out the vendor ELF, which ath11k sends as bdf type 1 */
/* wifi_mem_real: name memory we really allocated, not a spot in the window */
static unsigned wifi_mem_real = 1;
/* wifi_m3: kilobytes of host memory to offer the radio for its crash dump */
static unsigned wifi_m3;
/* wifi_fw: another firmware file in the image's fw/ directory, for trying a different
 * image of the same DSP; empty means the phone's own amss.bin with its identity check */
static char wifi_fw[32];
/* the two regions the radio asked for, mapped once before the conversation starts */
static uint64_t mem_host_iova[2];


static vm_offset_t mem_host_memory[2];
static bool mem_host_ready;
/* HAKIOS: one pool for the radio.  The SMMU maps exactly this window, so the
 * firmware's blocks are slices of it, not mappings of their own. */
static vm_offset_t radio_pool_memory;
static uint64_t radio_pool_iova;
static unsigned radio_pool_size;
static unsigned wifi_early;
static bool wifi_memory_reserved;
static bool wifi_dma_ready;
static bool wifi_early_attempted;
static bool wifi_early_call;
static const char *wifi_status_error;

/* ath11k asks (through qmi.c) for the two blocks the firmware should write into: they are the
 * ones this driver mapped before the driver thread started, at the addresses stock CNSS uses.
 * Returning NULL leaves ath11k with its own allocation. */
void *hakios_qmi_fw_mem(unsigned index, unsigned size, unsigned long long *address);
static void pause_us(unsigned microseconds);

/* HAKIOS: a busy wait the lx shim can call without taking its own lock. */
unsigned
hakios_qmi_mode_after(void)
{
    return (wifi_mode_after);
}

unsigned
hakios_qmi_cal_first(void)
{
    return (wifi_cal_first);
}

unsigned
hakios_qmi_cal_delay(void)
{
    return (wifi_cal_delay);
}

unsigned
hakios_qmi_rereg_delay(void)
{
    return (wifi_rereg_delay);
}

bool
hakios_qmi_mission_reinit(void)
{
    return (wifi_mission_reinit != 0);
}

bool
hakios_qmi_vendor_seq(void)
{
    return wifi_vendor_seq;
}

unsigned
hakios_qmi_vayu_seq(void)
{
    return (wifi_vayu_seq);
}

bool
hakios_qmi_vendor_init(void)
{
    return wifi_vendor_init != 0;
}

unsigned
hakios_qmi_init_cmdid(void)
{
    return wifi_init_cmdid;
}

bool
hakios_qmi_wmi_nowait(void)
{
	return wifi_wmi_nowait != 0;
}

bool
hakios_qmi_wmi_init_first(void)
{
    return wifi_wmi_init_first != 0;
}

bool
hakios_qmi_mode_nowait(void)
{
    return wifi_mode_nowait != 0;
}

unsigned
hakios_qmi_feature_list(void)
{
    return wifi_feature_list;
}

unsigned
hakios_qmi_ind_extra(void)
{
	return wifi_ind_extra;
}

unsigned
hakios_qmi_bdf_fixed_addr(void)
{
	return wifi_bdf_fixed;
}

unsigned
hakios_qmi_bdf_support(void)
{
	return wifi_bdf_support;
}

unsigned
hakios_qmi_skip_cap(void)
{
	return wifi_skip_cap;
}

unsigned
hakios_qmi_skip_m3(void)
{
	return wifi_skip_m3;
}


unsigned long
hakios_qmi_m3_offset(void)
{
	return ((unsigned long)wifi_m3_at);
}

int
hakios_qmi_m3_place(size_t length, void **vaddr, uint64_t *iova)
{
	uint64_t at = radio_pool_iova + (uint64_t)wifi_m3_at;

	if (!radio_pool_size || (uint64_t)wifi_m3_at + length > (uint64_t)radio_pool_size) {
		return (-1);
	}
	memset((void *)(radio_pool_memory + wifi_m3_at), 0, length);
	*vaddr = (void *)(radio_pool_memory + wifi_m3_at);
	*iova = at;
	hakiospcie_tl("QMI probe: the M3 image is placed at %#llx+%#x = %#llx\n",
	    radio_pool_iova, wifi_m3_at, at);
	return (0);
}

unsigned
hakios_qmi_cal_done(void)
{
	if (wifi_cal_done == 2u) {
		return qmi_second_boot ? 1u : 0u;
	}
	return wifi_cal_done;
}

void
hakios_qmi_pause(unsigned milliseconds)
{
    for (unsigned i = 0; i < milliseconds; i++) { pause_us(1000); }
}

int hakios_qmi_bdf_elf(void) { return wifi_bdf_elf != 0; }
int hakios_qmi_noregdb(void)
{
	return wifi_noregdb != 0;
}

int hakios_qmi_noboard(void)
{
	return wifi_noboard != 0;
}

unsigned hakios_qmi_txn_skip(void) {
        return wifi_txn_skip;
}
unsigned hakios_qmi_chunk(unsigned fallback) {
        return wifi_board_chunk ? wifi_board_chunk : fallback;
}
int hakios_qmi_skip_bdf(void) { return wifi_skip_bdf != 0; }

void *
hakios_qmi_fw_mem(unsigned index, unsigned size, unsigned long long *address)
{
	static const unsigned block[2] = { 6160384u, 3801088u };

	if (index >= 2 || !mem_host_ready || !mem_host_iova[index] || !mem_host_memory[index]) {
		return (NULL);
	}
	if (size > block[index]) {
		hakiospcie_tl("QMI probe: the radio asks %u bytes of block %u, which has %u\n",
		    size, index, block[index]);
		return (NULL);
	}
	*address = mem_host_iova[index];
	return ((void *)mem_host_memory[index]);
}
struct hakiospcie_packet { struct hakiospcie_packet *next; unsigned length; uint8_t data[]; };
static struct {
    volatile bool enabled, wanted, running, failed;
    bool attached, called;
    unsigned queued;
    struct hakiospcie_packet *first, *last;
} driver_runtime;

/* Qualcomm's hypervisor emulates some SMMU registers. Use simple register
 * operands, as the existing Adreno driver does; never STR WZR or indexed STR. */
static uint32_t __attribute__((noinline)) rd(vm_offset_t base, unsigned offset) {
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(base + offset) : "memory");
    return value;
}
static unsigned wifi_reglog;
static unsigned wifi_syserr;   /* hakios-syserr */   /* hakios-reglog-knob */
static int reg_log_all;                 /* hakios-reglog: log the restart's own register writes */
static unsigned reg_log_writes;
static void __attribute__((noinline)) wr(vm_offset_t address, uint32_t value) {
    if (reg_log_all && bar && address >= bar && (address - bar) < 0x80000u && reg_log_writes < 4000u) {
        hakiospcie_tl("bar write %#x = %#x (%u)\n", (unsigned)(address - bar), value, reg_log_writes++);
    }
    __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
static void __attribute__((noinline)) wr16(vm_offset_t address, uint16_t value) {
    __asm__ volatile("strh %w0, [%1]" : : "r"(value), "r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
static void __attribute__((noinline)) wr64(vm_offset_t address, uint64_t value) {
    __asm__ volatile("str %0, [%1]" : : "r"(value), "r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint64_t __attribute__((noinline)) rd64(vm_offset_t address) {
    uint64_t value;
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}
static void pause_us(unsigned us) { delay_for_interval(us, NSEC_PER_USEC); }
static bool wait_mask(vm_offset_t base, unsigned offset, uint32_t mask, uint32_t value) {
    for (unsigned i = 0; i < 1000; i++) {
        if ((rd(base, offset) & mask) == value) { return true; }
        pause_us(10);
    }
    hakiospcie_tl("wifi-pcie: wait failed offset %#x mask %#x value %#x actual %#x\n",
        offset, mask, value, rd(base, offset));
    return false;
}
/* Only our masked GCC bits are restored; unrelated USB/display votes survive. */
static struct { unsigned offset; uint32_t mask, value; } saved_gcc[16];
static unsigned saved_count;
static struct { unsigned offset; uint32_t value; } saved_parf[12];
static unsigned parf_count;
static struct { unsigned offset; uint32_t value; bool half; } saved_dbi[8];
static unsigned dbi_count;
static void change_dbi(unsigned offset, uint32_t value, bool half) {
    unsigned i;
    for (i = 0; i < dbi_count; i++) { if (saved_dbi[i].offset == offset) { break; } }
    if (i == dbi_count) {
        if (dbi_count == sizeof(saved_dbi) / sizeof(saved_dbi[0])) { panic("Wi-Fi DBI journal full"); }
        saved_dbi[i].offset = offset; saved_dbi[i].value = rd(dbi, offset); saved_dbi[i].half = half; dbi_count++;
    }
    if (half) { wr16(dbi + offset, value); } else { wr(dbi + offset, value); }
}
static void change_parf(unsigned offset, uint32_t value) {
    unsigned i;
    for (i = 0; i < parf_count; i++) { if (saved_parf[i].offset == offset) { break; } }
    if (i == parf_count) {
        if (parf_count == sizeof(saved_parf) / sizeof(saved_parf[0])) { panic("Wi-Fi PARF journal full"); }
        saved_parf[i].offset = offset; saved_parf[i].value = rd(parf, offset); parf_count++;
    }
    wr(parf + offset, value);
}
static void change_gcc(unsigned offset, uint32_t mask, uint32_t value) {
    unsigned i;
    for (i = 0; i < saved_count; i++) { if (saved_gcc[i].offset == offset) { break; } }
    if (i == saved_count) {
        if (saved_count == sizeof(saved_gcc) / sizeof(saved_gcc[0])) { panic("Wi-Fi register journal full"); }
        saved_gcc[i].offset = offset; saved_gcc[i].mask = 0; saved_gcc[i].value = rd(gcc, offset);
        saved_count++;
    }
    saved_gcc[i].mask |= mask;
    wr(gcc + offset, (rd(gcc, offset) & ~mask) | (value & mask));
}
/* Final, non-sleeping fallback after other CPUs have stopped. Normal return
 * calls hakiospcie_wifi_stop() while threads can still drain their queues. */
void hakiospcie_wifi_quiesce(void) {
    if (!bar_saved && !link_started && !radio_started) { return; }
    driver_runtime.wanted = false;
    driver_runtime.enabled = false;
    if (bar_saved && (rd(dbi, 0x80) & (1u << 29))) {
        if (msi_saved) { wr16(config + msi_offset + 2, msi_old_control & ~1u); }
        wr16(config + 4, endpoint_command_old & ~6u);
    }
    if (pins && perst_saved) {
        wr(pins + 94 * 0x1000 + 4, rd(pins, 94 * 0x1000 + 4) & ~2u);
    }
    if (pins && radio_started) {
        wr(pins + 64 * 0x1000 + 4, rd(pins, 64 * 0x1000 + 4) & ~2u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    hakiospcie_tl("wifi-pcie: emergency endpoint reset; DMA pages retained; Android reboot required\n");
}

/* ---- the firmware's own milestones, kept for the end of the run ---------------------------------- */

#define HAKIOS_STEPS 32

static struct {
	int ret;
	unsigned ee;
	unsigned long long ms;
	bool valid;
} qmi_steps[HAKIOS_STEPS];

static unsigned qmi_cal_done_frames;
static unsigned qmi_fw_ready_frames;
static uint16_t cfg_rd_pairs[48];
static unsigned cfg_rd_count;

unsigned
hakios_qmi_cal_done_frames(void)
{
	return (qmi_cal_done_frames);
}

unsigned
hakios_qmi_fw_ready_frames(void)
{
	return (qmi_fw_ready_frames);
}

unsigned
hakios_qmi_keep_pool(void)
{
	return (radio_pool_iova != 0 && wifi_keep_pool != 0);
}

unsigned
hakios_qmi_boot2_cal(void)
{
	return wifi_boot2_cal;
}
unsigned
hakios_qmi_mission_retry(void)
{
	return wifi_mission_retry;
}

unsigned
hakios_qmi_ceq40(void)
{
	return wifi_ceq40;
}

unsigned
hakios_qmi_off_before(void)
{
	return wifi_off_before;
}

unsigned
hakios_qmi_boot2_bare(void)
{
    return wifi_boot2_bare;
}

unsigned
hakios_qmi_ee(void)
{
	if (bar == 0) {
		return (0xffffffffu);
	}
	return ((unsigned)(rd(bar, 0x128) & 0x3fu));
}

void
hakios_qmi_step(int idx, int ret)
{
	uint64_t ns;

	if (idx < 0 || idx >= HAKIOS_STEPS) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	qmi_steps[idx].ret = ret;
	qmi_steps[idx].ee = hakios_qmi_ee();
	qmi_steps[idx].ms = ns / 1000000ull;
	qmi_steps[idx].valid = true;
}

void
hakios_qmi_ce_survey(void)
{
	unsigned p;

	for (p = 0; p < 12; p++) {
		unsigned long base = 0x1b80000ul + p * 0x2000ul;
		uint32_t sl = hakiospcie_wifi_register_read(base + 0x00ul);
		uint32_t sh = hakiospcie_wifi_register_read(base + 0x04ul);
		uint32_t si = hakiospcie_wifi_register_read(base + 0x08ul);
		uint32_t dl = hakiospcie_wifi_register_read(base + 0x400ul);
		uint32_t dh = hakiospcie_wifi_register_read(base + 0x404ul);
		uint32_t di = hakiospcie_wifi_register_read(base + 0x408ul);

		if (!sl && !sh && !dl && !dh && !si && !di) {
			continue;
		}
		hakiospcie_tl("QMI probe: ce survey pipe %u src %#x%08x hp %u tp %u dst %#x%08x dhp %u dtp %u\n",
		    p, sh, sl, si & 0xffffu, (si >> 16) & 0xffffu,
		    dh, dl, di & 0xffffu, (di >> 16) & 0xffffu);
	}
}

void
hakios_qmi_cfg_dump(void)
{
	if (hakios_rm_len) {
		char line[256];
		unsigned k, at = 0;
		at += snprintf(line + at, sizeof(line) - at, "QMI probe: respond_mem %u:", hakios_rm_len);
		for (k = 0; k < hakios_rm_len && at + 4 < sizeof(line); k++)
			at += snprintf(line + at, sizeof(line) - at, " %02x", hakios_rm_frame[k]);
		hakiospcie_tl("%s\n", line);
	}

	unsigned i, at = 0;
	char line[160];

	if (!cfg_rd_count) {
		return;
	}
	for (i = 0; i < cfg_rd_count; i++) {
		at += snprintf(line + at, sizeof(line) - at, "%u ", (unsigned)cfg_rd_pairs[i]);
		if (at > 120 || i + 1 == cfg_rd_count) {
			hakiospcie_tl("QMI probe: cfg 0x14 ids (%u): %s\n", cfg_rd_count, line);
			at = 0;
		}
	}
}

void
hakios_qmi_step_dump(void)
{
	int i;

	for (i = 0; i < HAKIOS_STEPS; i++) {
		if (!qmi_steps[i].valid) {
			continue;
		}
		hakiospcie_tl("QMI probe: dp step %d ret %d EE %#x at %llu ms\n",
		    i, qmi_steps[i].ret, qmi_steps[i].ee, qmi_steps[i].ms);
	}
	hakiospcie_tl("QMI probe: dp end EE %#x\n", hakios_qmi_ee());
}

void hakiospcie_wifi_stop(void) {
    driver_quiesce();
    if (!saved_count && !parf_count && !perst_saved) { return; }
    if (bar_saved) {
        if (rd(dbi, 0x80) & (1u << 29)) {
            if (msi_saved) {
                wr16(config + msi_offset + 2, msi_old_control & ~1u);
                if (msi_old_control & 0x100) { wr(config + msi_mask_offset, msi_old_mask); }
                wr(config + msi_offset + 4, msi_old_low);
                if (msi_old_control & 0x80) { wr(config + msi_offset + 8, msi_old_high); }
                wr16(config + msi_data_offset, msi_old_data); wr16(config + msi_offset + 2, msi_old_control);
                bool restored = (rd(config, msi_offset) >> 16) == msi_old_control &&
                    rd(config, msi_offset + 4) == msi_old_low && (rd(config, msi_data_offset) & 0xffff) == msi_old_data &&
                    (!(msi_old_control & 0x80) || rd(config, msi_offset + 8) == msi_old_high) &&
                    (!(msi_old_control & 0x100) || rd(config, msi_mask_offset) == msi_old_mask);
                hakiospcie_tl("wifi-pcie: PCI MSI disabled and original configuration restored\n");
                hakiospcie_tl("wifi-pcie: PCI MSI restore readback %s\n", restored ? "verified" : "failed");
                msi_saved = false;
            }
            wr16(config + 4, endpoint_command_old & ~6u);
            if (bus_master_was_enabled) {
                hakiospcie_tl("wifi-pcie: endpoint bus master clear %s\n", (rd(config, 4) & 4) ? "failed" : "verified");
            }
            wr(config + 0x14, bar1_old); wr(config + 0x10, bar0_old);
            wr16(config + 4, endpoint_command_old);
            hakiospcie_tl("wifi-pcie: endpoint BAR and memory decode restored\n");
        } else { hakiospcie_tl("wifi-pcie: endpoint link lost during cleanup; PERST reset required\n"); }
        bar_saved = false;
    }
    while (iatu_count) {
        unsigned n = --iatu_count;
        vm_offset_t at = dbi + 0x1000 + 0x200 * n;
        wr(at + 4, 0);
        for (unsigned i = 0; i < 7; i++) { if (i != 1) { wr(at + 4 * i, iatu_values[n][i]); } }
        wr(at + 4, iatu_values[n][1]);
    }
    if (link_started) {
        wr(parf + 0x1b0, rd(parf, 0x1b0) & ~(1u << 8));
        wr(pins + 94 * 0x1000 + 4, rd(pins, 94 * 0x1000 + 4) & ~2u);
        pause_us(1000);
        link_started = false;
    }
    dma_restore(); /* endpoint is in reset before any translation is removed */
    if (sid_saved) {
        for (unsigned i = 0; i < 256; i++) { wr(parf + 0x2000 + 4 * i, sid_table_old[i]); }
        wr(parf + 0x2c00, sid_cfg_old);
        sid_saved = false;
        hakiospcie_tl("wifi-pcie: BDF/SID table restored after endpoint reset\n");
    }
    while (dbi_count) {
        unsigned i = --dbi_count;
        if (saved_dbi[i].half) { wr16(dbi + saved_dbi[i].offset, saved_dbi[i].value); }
        else { wr(dbi + saved_dbi[i].offset, saved_dbi[i].value); }
    }
    if (radio_started) {
        wr(pins + 64 * 0x1000 + 4, rd(pins, 64 * 0x1000 + 4) & ~2u);
        pause_us(1000);
    }
    if (phy_started) {
        wr(phy + 0x200, 1); /* PCS software reset */
        wr(phy + 0x244, 0); /* PCS stop */
        wr(phy + 0x240, 0); /* vendor PHY power-down */
        change_gcc(0x52008, 1u << 4, 0);
        phy_started = false;
    }
    /* The vendor switches PIPE back to XO before collapsing this domain. */
    if (parf_count) { change_gcc(0x6b054, 3, 2); }
    while (parf_count) {
        unsigned i = --parf_count;
        wr(parf + saved_parf[i].offset, saved_parf[i].value);
    }
    while (saved_count) {
        unsigned i = --saved_count;
        wr(gcc + saved_gcc[i].offset,
            (rd(gcc, saved_gcc[i].offset) & ~saved_gcc[i].mask) |
            (saved_gcc[i].value & saved_gcc[i].mask));
        if (saved_gcc[i].offset == 0x6b05c) {
            wr(gcc + 0x6b058, rd(gcc, 0x6b058) | 1);
            (void)wait_mask(gcc, 0x6b058, 1, 0);
        }
    }
    if (perst_saved) {
        wr(pins + 94 * 0x1000 + 4, perst_io);
        wr(pins + 94 * 0x1000, perst_cfg);
        perst_saved = false;
    }
    if (radio_started) {
        wr(pins + 64 * 0x1000 + 4, radio_io); wr(pins + 64 * 0x1000, radio_cfg);
        wr(pins + 95 * 0x1000 + 4, clkreq_io); wr(pins + 95 * 0x1000, clkreq_cfg);
        radio_started = false;
        hakiospcie_tl("wifi-pcie: WLAN_EN/CLKREQ restored; endpoint held off\n");
    }
    hakiospcie_tl("wifi-pcie: GCC votes restored; RPMh supply votes retained until reboot; %s\n",
        bus_master_was_enabled ? "endpoint DMA stopped before unmap" : "DMA never enabled");
}
static bool platform_is_lemonade(void) {
#if defined(ZETA_WIFI)
    /*
     * Surface Duo 2 (zeta) port: the same SM8350 radio wiring as mars, checked against the Duo's
     * vendor_boot DT ("Lahaina V2.1"): cnss-qca6490 wlan-en gpio64, bt-en gpio65, sw-ctrl gpio153;
     * pcie0 perst gpio94, clkreq gpio95, wake gpio96, the identical 75-entry qcom,phy-sequence, and
     * supplies smpe2/smpb11/smpb10/smpc1/smpb12/ldoe7. The boot argument is the opt-in.
     */
    hakiospcie_tl("wifi-pcie: zeta (Surface Duo 2, SM8350): mars radio wiring\n");
    return true;
#endif
    DTEntry entry;
    const void *value;
    unsigned size;
    /*
     * mars hands the kernel the vendor's Linux-shaped tree: there is no /arm-io and nothing
     * names the machine (the CNSS node is there, at /soc/qcom,cnss-qca6490@b0000000).  The
     * boot argument hakiospcie_wifi= is the opt-in, so a tree that says nothing is not a
     * refusal; only a tree that names a different machine is.
     */
    if (SecureDTLookupEntry(NULL, "/arm-io", &entry) != kSuccess) {
        hakiospcie_tl("wifi-pcie: no /arm-io here (vendor-shaped tree); the boot argument is the opt-in\n");
        return true;
    }
    if (SecureDTGetProperty(entry, "device_type", &value, &size) != kSuccess) {
        hakiospcie_tl("wifi-pcie: /arm-io names no machine; the boot argument is the opt-in\n");
        return true;
    }
    hakiospcie_tl("wifi-pcie: /arm-io device_type is \"%.*s\" (%u bytes)\n",
        (int)(size > 0 && ((const char *)value)[size - 1] == 0 ? size - 1 : size),
        (const char *)value, size);
    /* The OnePlus 9 says "lemonade"; this tree runs on mars (Mi 11 Pro), the same SM8350. */
    return (size == sizeof("lemonade") && !memcmp(value, "lemonade", size)) ||
        (size == sizeof("mars") && !memcmp(value, "mars", size));
}

static bool inspect(void) {
    static const struct { const char *name; unsigned offset; } clocks[] = {
        {"gdsc", 0x6b004}, {"core_reset", 0x6b000}, {"phy_reset", 0x6c01c},
        {"vote0", 0x52000}, {"vote1", 0x52008}, {"collapse_vote", 0x52128},
        {"cfg_ahb", 0x6b024}, {"aux", 0x6b028}, {"mstr_axi", 0x6b01c},
        {"slv_axi", 0x6b014}, {"q2a_axi", 0x6b010}, {"pipe", 0x6b030},
        {"clkref", 0x8c004}, {"rchng", 0x6b038}, {"tbu", 0x9000c},
        {"ddrss", 0x8d080}, {"aggre0", 0x6b080}, {"aggre1", 0x8d084},
        {"aux_src", 0x6b058}, {"aux_cfg", 0x6b05c}, {"pipe_src", 0x6b054},
        {"rchng_src", 0x6b03c}, {"rchng_cfg", 0x6b040}
    };
    static const unsigned gpio[] = {64, 65, 94, 95, 96, 153};
    gcc = ml_io_map_unmappable(0x100000, 0x100000, VM_WIMG_IO);
    pins = ml_io_map_unmappable(0xf100000, 0x100000, VM_WIMG_IO);
    if (!gcc || !pins) { return false; }
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
        hakiospcie_tl("wifi-pcie: GCC %s %#x = %#x\n", clocks[i].name,
            clocks[i].offset, rd(gcc, clocks[i].offset));
    }
    for (unsigned i = 0; i < sizeof(gpio) / sizeof(gpio[0]); i++) {
        hakiospcie_tl("wifi-pcie: GPIO%u cfg %#x io %#x irq %#x\n", gpio[i],
            rd(pins, gpio[i] * 0x1000), rd(pins, gpio[i] * 0x1000 + 4),
            rd(pins, gpio[i] * 0x1000 + 8));
    }
    /* A read of an unpowered interconnect can abort the CPU. */
    if (!(rd(gcc, 0x6b004) & (1u << 31)) || (rd(gcc, 0x6b000) & 1) ||
        ((rd(gcc, 0x6b024) | rd(gcc, 0x6b01c) | rd(gcc, 0x6b014)) & (1u << 31))) {
        hakiospcie_tl("wifi-pcie: PCIe power/clocks not ready; PARF/DBI/endpoint not accessed\n");
        return true;
    }
    parf = ml_io_map_unmappable(0x1c00000, 0x3000, VM_WIMG_IO);
    if (!parf) { return false; }
    hakiospcie_tl("wifi-pcie: PARF sys %#x pm %#x phy %#x ltssm %#x device_type %#x\n",
        rd(parf, 0), rd(parf, 0x20), rd(parf, 0x40), rd(parf, 0x1b0), rd(parf, 0x1000));
    hakiospcie_tl("wifi-pcie: inspection leaves DBI/endpoint untouched\n");
    return true;
}
