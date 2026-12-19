/* Part of hakios.wifi_pcie.c: MHI probe, power rail/reset control and Wi-Fi init (included in order). */
static bool mhi_probe(unsigned step) {
    if (!mhi_ready()) { return false; }
    if (step == 18) { return true; }
    if (!mhi_full_firmware()) { return false; }
    if (step == 19) { return true; }
    if (wifi_boot2_wait) {
        unsigned waited = 0;
        while (waited <= wifi_boot2_wait) {
            hakiospcie_tl("wifi-pcie: second boot settle +%u ms: EE %#x MHI %#x BHIE %#x\n",
                waited, rd(bar, 0x128), rd(bar, 0x48), rd(bar, 0x224));
            if ((rd(bar, 0x128) & 0x3fu) != 2u) { break; }
            hakios_qmi_pause(100);
            waited += 100;
        }
    }

    if (!ipcr_probe(step)) { return false; }
    return step < 22 || driver_probe();
}

static bool power_root(unsigned step) {
    printf("wifi-pcie: POWERROOT step %u forced %u\n", step, wifi_forced_relink);
    /* Do not reset a root complex inherited in use, unless a warm restart
     * after the calibration off asked for exactly that. */
    if (!(rd(gcc, 0x6b024) & (1u << 31)) && !wifi_forced_relink) {
        wifi_status_error = "root-clocked";
        hakiospcie_tl("wifi-pcie: root already clocked; refusing reset/power experiment\n");
        return false;
    }
    if (!hakiospcie_radio_supply_on("ldob6", 1200)) {
        hakiospcie_tl("wifi-pcie: stage 2 rail ldob6 1200 mV was refused\n");
        return false;
    }
    if (!hakiospcie_radio_supply_on("ldob5", 880)) {
        hakiospcie_tl("wifi-pcie: stage 2 rail ldob5 880 mV was refused\n");
        return false;
    }
    hakiospcie_tl("wifi-pcie: stage 2 rails complete\n");
    if (step == 2) { return true; }
    change_gcc(0x52128, 1, 0); /* PCIe0's votable power domain */
    if (!wait_mask(gcc, 0x6b004, 1u << 31, 1u << 31)) { return false; }
    change_gcc(0x6b004, 1u << 11, 1u << 11); /* retain flip-flops */
    hakiospcie_tl("wifi-pcie: stage 3 power-domain complete\n");
    if (step == 3) { return true; }
    change_gcc(0x6b054, 3, 0); /* gcc_parent_map_4: external PHY PIPE */
    /* AUX = XO / 1, no M/N mode; preserve other RCG fields. */
    change_gcc(0x6b05c, 0x371f, 1);
    wr(gcc + 0x6b058, rd(gcc, 0x6b058) | 1);
    if (!wait_mask(gcc, 0x6b058, 1, 0)) { return false; }
    change_gcc(0x52000, (1u << 11) | (1u << 12) | (1u << 18) | (1u << 19) | (1u << 22),
        (1u << 11) | (1u << 12) | (1u << 18) | (1u << 19) | (1u << 22));
    change_gcc(0x8c004, 1, 1); /* root refclk, present in device clock list */
    change_gcc(0x52008, 0x2f, 0x2f); /* cfg, master, slave, aux, q2a; no PIPE */
    if (!wait_mask(gcc, 0x6b024, 1u << 31, 0) || !wait_mask(gcc, 0x6b014, 1u << 31, 0) ||
        !wait_mask(gcc, 0x6b028, 1u << 31, 0) || !wait_mask(gcc, 0x6b038, 1u << 31, 0)) { return false; }
    hakiospcie_tl("wifi-pcie: stage 4 clocks complete M/S/CFG %#x/%#x/%#x\n",
        rd(gcc, 0x6b01c), rd(gcc, 0x6b014), rd(gcc, 0x6b024));
    if (step == 4) { return true; }
    perst_cfg = rd(pins, 94 * 0x1000); perst_io = rd(pins, 94 * 0x1000 + 4);
    perst_saved = true;
    wr(pins + 94 * 0x1000 + 4, perst_io & ~2u);
    wr(pins + 94 * 0x1000, (perst_cfg & ~0x3fcu) | (1u << 9));
    pause_us(1000); /* hold the endpoint in reset throughout these probes */
    change_gcc(0x6b000, 1, 1); pause_us(1000); change_gcc(0x6b000, 1, 0);
    change_gcc(0x6c01c, 1, 1); pause_us(1000); change_gcc(0x6c01c, 1, 0);
    hakiospcie_tl("wifi-pcie: stage 5 resets complete\n");
    if (step == 5) { return true; }
    parf = ml_io_map_unmappable(0x1c00000, 0x3000, VM_WIMG_IO);
    dbi = ml_io_map_unmappable(0x60000000, 0x2000, VM_WIMG_IO);
    if (!parf || !dbi) { return false; }
    hakiospcie_tl("wifi-pcie: stage 6 reading PARF first %#x\n", rd(parf, 0));
    /* pci-msm.c initializes PARF routing BEFORE any DesignWare DBI access. */
    change_parf(0x1000, 4); /* root complex mode */
    change_parf(0x40, rd(parf, 0x40) & ~1u); /* PCIe clocks/reset path */
    change_parf(0x350, 0); /* DBI base */
    change_parf(0, 0x365e);
    change_parf(0x174, rd(parf, 0x174) | (1u << 4));
    change_parf(0x358, 0x4000000);
    change_parf(0x1a8, rd(parf, 0x1a8) | (1u << 31));
    hakiospcie_tl("wifi-pcie: stage 6 controller routing complete; DBI not yet read\n");
    if (step == 6) { return true; }
    phy = ml_io_map_unmappable(0x1c06000, 0x2000, VM_WIMG_IO);
    if (!phy) { return false; }
    hakiospcie_tl("wifi-pcie: stage 7 programming board PHY sequence\n");
    phy_started = true;
    for (unsigned i = 0; i < sizeof(hakiospcie_pcie_phy) / sizeof(hakiospcie_pcie_phy[0]); i++) {
        wr(phy + hakiospcie_pcie_phy[i].offset, hakiospcie_pcie_phy[i].value);
    }
    pause_us(1000);
    change_gcc(0x52008, 1u << 4, 1u << 4);
    if (!wait_mask(phy, 0x214, 1u << 6, 0)) { return false; }
    hakiospcie_tl("wifi-pcie: stage 7 PHY ready status %#x PIPE %#x; PERST held low\n", rd(phy, 0x214), rd(gcc, 0x6b030));
    if (step == 7) { return true; }
    uint32_t id = rd(dbi, 0);
    hakiospcie_tl("wifi-pcie: powered root id %#x command %#x link %#x PARF %#x\n",
        id, rd(dbi, 4), rd(dbi, 0x80), rd(parf, 0));
    if (id != 0x010c17cb) { return false; }
    if (step == 8) { return true; }
    /* CNSS QCA6490: keep BT unchanged; refuse to disturb an enabled radio. */
    if (((rd(pins, 64 * 0x1000 + 4) | rd(pins, 65 * 0x1000 + 4)) & 1) && !wifi_forced_relink) {
        hakiospcie_tl("wifi-pcie: radio already enabled; refusing shared power experiment\n");
        return false;
    }
    /* Board supply phandles -> RPMh resource names, from its regulator nodes. */
    if (!hakiospcie_radio_supply_on("smpb10", 1800) || !hakiospcie_radio_supply_on("ldoe7", 2800) ||
        !hakiospcie_radio_supply_on("smpe2", 950) || !hakiospcie_radio_supply_on("smpb11", 950) ||
        !hakiospcie_radio_supply_on("smpc1", 1880) || !hakiospcie_radio_supply_on("smpb12", 1350)) { return false; }
    radio_cfg = rd(pins, 64 * 0x1000); radio_io = rd(pins, 64 * 0x1000 + 4);
    clkreq_cfg = rd(pins, 95 * 0x1000); clkreq_io = rd(pins, 95 * 0x1000 + 4);
    radio_started = true;
    wr(pins + 95 * 0x1000, (clkreq_cfg & ~0x3ffu) | 7); /* alt1, pull-up, 2 mA input */
    pause_us(100000); /* required after BT_EN is observed low */
    wr(pins + 64 * 0x1000 + 4, radio_io | 2);
    wr(pins + 64 * 0x1000, (radio_cfg & ~0x3ffu) | 0x303); /* GPIO, pull-up, 10 mA output */
    pause_us(1000);
    if (!(rd(pins, 64 * 0x1000 + 4) & 1)) { return false; }
    hakiospcie_tl("wifi-pcie: stage 9 radio rails and WLAN_EN ready; PERST held low\n");
    if (step == 9) { return true; }
    /* Gen1 bring-up first. Status bits use W1C: modify only the low control half. */
    change_dbi(0xa0, (rd(dbi, 0xa0) & ~0xfu) | 1, true);
    change_dbi(0x80, rd(dbi, 0x80) & ~3u, true); /* no ASPM until power management exists */
    pause_us(10000);
    wr(pins + 94 * 0x1000 + 4, rd(pins, 94 * 0x1000 + 4) | 2);
    pause_us(1000);
    link_started = true;
    change_parf(0x1b0, rd(parf, 0x1b0) | (1u << 8));
    bool linked = false;
    for (unsigned i = 0; i < 100; i++) {
        if ((rd(dbi, 0xf28) & (1u << 10)) && (rd(dbi, 0x80) & (1u << 29))) { linked = true; break; }
        pause_us(5000);
    }
    hakiospcie_tl("wifi-pcie: link %s ELBI %#x status %#x LTSSM %#x\n",
        linked ? "up" : "timeout", rd(dbi, 0xf28), rd(dbi, 0x80), rd(parf, 0x1b0));
    if (!linked) { return false; }
    hakiospcie_tl("wifi-pcie: stage 10 PCIe link ready; DMA disabled\n");
    if (step == 10) { return true; }
    config = ml_io_map_unmappable(0x60100000, 0x1000, VM_WIMG_IO);
    if (!config || (rd(dbi, 0x1004) & (1u << 31))) { return false; }
    change_dbi(0x18, (rd(dbi, 0x18) & 0xff000000u) | 0x010100, false);
    for (unsigned i = 0; i < 7; i++) { iatu_values[0][i] = rd(dbi, 0x1000 + 4 * i); }
    iatu_count = 1;
    wr(dbi + 0x1004, 0);
    wr(dbi + 0x1000, 4); /* outbound CFG0, bus 1/device 0/function 0 */
    wr(dbi + 0x1008, 0x60100000); wr(dbi + 0x100c, 0);
    wr(dbi + 0x1010, 0x60100fff); wr(dbi + 0x1014, 0x01000000); wr(dbi + 0x1018, 0);
    wr(dbi + 0x1004, 1u << 31);
    if (!wait_mask(dbi, 0x1004, 1u << 31, 1u << 31)) { return false; }
    pause_us(1000);
    uint32_t endpoint = rd(config, 0), command = rd(config, 4), revision = rd(config, 8);
    hakiospcie_tl("wifi-pcie: endpoint id %#x command %#x class/revision %#x\n", endpoint, command, revision);
    if (endpoint != 0x110317cb || (command & 4)) { return false; }
    if (step == 11) { return true; }
    if (rd(dbi, 0x1204) & (1u << 31)) { return false; }
    bar = ml_io_map_unmappable(0x60400000, 0x200000, VM_WIMG_IO);
    if (!bar) { return false; }
    bar0_old = rd(config, 0x10); bar1_old = rd(config, 0x14); endpoint_command_old = command & 0xffff;
    if ((bar0_old & 7) != 4) { /* Known board BAR0 is 64-bit memory. */
        hakiospcie_tl("wifi-pcie: unexpected BAR type %#x; mapping refused\n", bar0_old & 15);
        return false;
    }
    bar_saved = true;
    wr(config + 0x10, 0x60400000 | (bar0_old & 15)); wr(config + 0x14, 0);
    change_dbi(0x20, 0x60506040, false); /* bridge window 0x60400000..0x605fffff */
    change_dbi(4, (rd(dbi, 4) & ~4u) | 2, true); /* memory decode, no bus master */
    for (unsigned i = 0; i < 7; i++) { iatu_values[1][i] = rd(dbi, 0x1200 + 4 * i); }
    iatu_count = 2;
    wr(dbi + 0x1204, 0); wr(dbi + 0x1200, 0); /* outbound MEM */
    wr(dbi + 0x1208, 0x60400000); wr(dbi + 0x120c, 0); wr(dbi + 0x1210, 0x605fffff);
    wr(dbi + 0x1214, 0x60400000); wr(dbi + 0x1218, 0); wr(dbi + 0x1204, 1u << 31);
    if (!wait_mask(dbi, 0x1204, 1u << 31, 1u << 31)) { return false; }
    wr16(config + 4, (endpoint_command_old & ~4u) | 2);
    pause_us(1000);
    if (rd(config, 4) & 4) { return false; }
    uint32_t hw = rd(bar, 0x224), length = rd(bar, 0), version = rd(bar, 8);
    uint32_t bhi = rd(bar, 0x28), bhie = rd(bar, 0x2c), status = rd(bar, 0x48);
    hakiospcie_tl("wifi-pcie: BAR TCSR version %#x (major %u minor %#x) MHI len %#x version %#x status %#x BHI %#x BHIE %#x\n",
        hw, (hw >> 8) & 15, hw & 255, length, version, status, bhi, bhie);
    if (hw == 0 || hw == ~0u || !length || length == ~0u || !bhi || bhi > 0x1fff80 || (bhi & 3)) { return false; }
    /* Read only non-identifying boot state, never BHI serial/key-hash registers. */
    uint32_t ee = rd(bar, bhi + 0x28), boot_status = rd(bar, bhi + 0x2c);
    hakiospcie_tl("wifi-pcie: BHI execution environment %u status %#x; no firmware transfer\n", ee, boot_status);
    if (ee > 6) { return false; }
    hakiospcie_tl("wifi-pcie: stage 12 BAR/MHI registers readable; endpoint bus master disabled\n");
    if (step == 12) { return true; }
    vm_offset_t smmu = ml_io_map_unmappable(0x15000000, 0x2000, VM_WIMG_IO);
    if (!smmu) { return false; }
    uint32_t scr0 = rd(smmu, 0), idr0 = rd(smmu, 0x20), idr1 = rd(smmu, 0x24);
    unsigned matches = idr0 & 255, valid = 0, covering = 0;
    if (scr0 == ~0u || !matches || matches > 255) { return false; }
    hakiospcie_tl("wifi-pcie: Apps SMMU control %#x idr0 %#x idr1 %#x\n", scr0, idr0, idr1);
    for (unsigned i = 0; i < matches; i++) {
        uint32_t smr = rd(smmu, 0x800 + 4 * i), s2cr = rd(smmu, 0xc00 + 4 * i);
        bool wide = (scr0 & (1u << 3)) != 0;
        if (!(wide ? s2cr & (1u << 10) : smr & (1u << 31))) { continue; }
        valid++;
        uint32_t stream = smr & (wide ? 0xffff : 0x7fff), mask = (smr >> 16) & (wide ? 0xffff : 0x7fff);
        if (((stream ^ 0x1c01) & ~mask) == 0) {
            covering++;
            hakiospcie_tl("wifi-pcie: SMMU match %u stream %#x mask %#x s2cr %#x\n", i, stream, mask, s2cr);
        }
    }
    hakiospcie_tl("wifi-pcie: stage 13 SMMU survey complete; %u/%u matches used, %u cover endpoint; SMMU writes=0\n", valid, matches, covering);
    if (step == 13) { return true; }
    if (covering || !route_endpoint()) { return false; }
    hakiospcie_tl("wifi-pcie: power_root step %u at the SMMU decision (covering %u)\n", step, covering);
    if (step == 14) { return true; }
    /* a re-attach needs the extended (MHI arena + uncached control alias) DMA
     * setup even though it stops at stage 15, because the stop released it */
    wifi_status_error = "dma-prepare";
    bool dma_ok = dma_prepare(step >= 18 || wifi_forced_relink != 0);
    hakiospcie_tl("wifi-pcie: power_root step %u dma_prepare %d (extended %d)\n",
        step, (int)dma_ok, (int)(step >= 18 || wifi_forced_relink != 0));
    if (!dma_ok) { return false; }
    wifi_dma_ready = true;
    if (step == 15) { return true; }
    if (step == 16) { return dma_fault_probe(); }
    wifi_status_error = "rddm-vectors";
    if (!rddm_vec_prepare()) {
        hakiospcie_tl("wifi-pcie: continuing without the early RDDM receive vectors\n");
    }
    if (wifi_early && !wifi_memory_reserved) {
        wifi_status_error = "radio-pool";
        if (!radio_windows_prepare()) { return false; }
        wifi_memory_reserved = true;
        wifi_status_error = NULL;
        hakiospcie_tl("wifi-pcie: early low-memory DMA and radio pool reserved\n");
        return true;
    }
    if (!firmware_probe()) { return false; }
    return step == 17 || mhi_probe(step);
}
void
hakiospcie_wifi_init_early(void)
{
    unsigned early = 0;

    if (!PE_parse_boot_argn("wifi_early", &early, sizeof(early)) || !early) { return; }
    wifi_early_call = true;
    hakiospcie_wifi_init();
    wifi_early_call = false;
}

#if defined(ZETA_WIFI)
extern unsigned zeta_hw_flags(void) __attribute__((weak_import));   /* ZetaHardware.c */
/* zhw bit 1: mip's verified runtime profile without its eight boot-args (zeta's line is full); explicit ones still win */
static bool zeta_wifi_profile(void) { return zeta_hw_flags != NULL && (zeta_hw_flags() & 2) != 0; }
#endif
void hakiospcie_wifi_init(void) {
    unsigned mode = 0;
    bool have = PE_parse_boot_argn("hakiospcie_wifi", &mode, sizeof(mode));
#if defined(ZETA_WIFI)
    if (!have && zeta_wifi_profile()) {
        have = true;
        mode = 24;
        wifi_board_cap = 0;
        wifi_mem_real = 1;
        wifi_board_elf = 1;
        wifi_grant = 1;
        strlcpy(wifi_fw, "amss.bin", sizeof(wifi_fw));
        hakiospcie_tl("wifi-pcie: zhw profile (mode 24, runtime, dma_verified, board_elf, grant, wifi_fw=amss.bin)\n");
    }
#endif
    PE_parse_boot_argn("wifi_early", &wifi_early, sizeof(wifi_early));
    printf("wifi-pcie: init entered; the argument says %s %u\n", have ? "yes" : "no", mode);
    if (!have || !mode) { return; }
    if (!platform_is_lemonade()) {
        hakiospcie_tl("wifi-pcie: refused on another platform\n");
        return;
    }
    if (mode < 1 || mode > 24) {
        hakiospcie_tl("wifi-pcie: mode %u unsupported; no hardware access\n", mode);
        return;
    }
    if (mode >= 17) {
        unsigned guard_verified = 0;
#if defined(ZETA_WIFI)
        if (zeta_wifi_profile()) guard_verified = 1;
#endif
        PE_parse_boot_argn("hakiospcie_dma_verified", &guard_verified, sizeof(guard_verified));
        if (guard_verified != 1) {
            hakiospcie_tl("wifi-pcie: firmware probe requires verified endpoint guard evidence\n");
            return;
        }
    }
    if (mode >= 2) {
        unsigned touch = 0, gpu = 0, cpu = 0, runtime = 0;
#if defined(ZETA_WIFI)
        if (zeta_wifi_profile()) runtime = 1;
#endif
        PE_parse_boot_argn("touchscreen", &touch, sizeof(touch));
        PE_parse_boot_argn("gpu", &gpu, sizeof(gpu));
        PE_parse_boot_argn("cpufreq", &cpu, sizeof(cpu));
        PE_parse_boot_argn("hakiospcie_runtime", &runtime, sizeof(runtime));
        /* Component probes retain their isolation requirement. Only the full
         * station lifecycle in the explicit integrated runtime may coexist
         * with graphics and input; it still requires the DMA guard above. */
        if ((touch || gpu || cpu) && !(mode == 24 && runtime == 1)) {
            hakiospcie_tl("wifi-pcie: power probe refused alongside touch/GPU/CPU-policy work\n");
            return;
        }
        if (mode == 24 && runtime == 1)
            hakiospcie_tl("wifi-pcie: integrated station runtime enabled\n");
    }
    PE_parse_boot_argn("wifi_mem_empty", &wifi_mem_empty, sizeof(wifi_mem_empty));
    PE_parse_boot_argn("wifi_seg0", &wifi_seg0, sizeof(wifi_seg0));
    PE_parse_boot_argn("wifi_seg1", &wifi_seg1, sizeof(wifi_seg1));
    PE_parse_boot_argn("wifi_mem_wait", &wifi_mem_wait, sizeof(wifi_mem_wait));
    PE_parse_boot_argn("wifi_qrtr_resume", &wifi_qrtr_resume, sizeof(wifi_qrtr_resume));
	PE_parse_boot_argn("wifi_credit", &wifi_credit, sizeof(wifi_credit));
	PE_parse_boot_argn("wifi_grant", &wifi_grant, sizeof(wifi_grant));
    PE_parse_boot_argn("wifi_feature_list", &wifi_feature_list, sizeof(wifi_feature_list));
    PE_parse_boot_argn("wifi_mode_nowait", &wifi_mode_nowait, sizeof(wifi_mode_nowait));
    PE_parse_boot_argn("wifi_cal_first", &wifi_cal_first, sizeof(wifi_cal_first));
    PE_parse_boot_argn("wifi_boot2_wait", &wifi_boot2_wait, sizeof(wifi_boot2_wait));
    PE_parse_boot_argn("wifi_boot2_bare", &wifi_boot2_bare, sizeof(wifi_boot2_bare));
    PE_parse_boot_argn("wifi_vendor_windows", &wifi_vendor_windows, sizeof(wifi_vendor_windows));
    PE_parse_boot_argn("wifi_cal_restore", &wifi_cal_restore, sizeof(wifi_cal_restore));
    PE_parse_boot_argn("wifi_off_before", &wifi_off_before, sizeof(wifi_off_before));
    PE_parse_boot_argn("wifi_mission_retry", &wifi_mission_retry, sizeof(wifi_mission_retry));
    PE_parse_boot_argn("wifi_ceq40", &wifi_ceq40, sizeof(wifi_ceq40));
    PE_parse_boot_argn("wifi_mode_raw", &wifi_mode_raw, sizeof(wifi_mode_raw));
    PE_parse_boot_argn("wifi_mac_cal", &wifi_mac_cal, sizeof(wifi_mac_cal));
    PE_parse_boot_argn("wifi_boot2_cal", &wifi_boot2_cal, sizeof(wifi_boot2_cal));
	PE_parse_boot_argn("wifi_cal_delay", &wifi_cal_delay, sizeof(wifi_cal_delay));
	PE_parse_boot_argn("wifi_rereg_delay", &wifi_rereg_delay, sizeof(wifi_rereg_delay));
	PE_parse_boot_argn("wifi_full_restart", &wifi_full_restart, sizeof(wifi_full_restart));
    PE_parse_boot_argn("wifi_relaunch", &wifi_relaunch, sizeof(wifi_relaunch));
    PE_parse_boot_argn("wifi_keep_pool", &wifi_keep_pool, sizeof(wifi_keep_pool));
    PE_parse_boot_argn("wifi_rail_cycle", &wifi_rail_cycle, sizeof(wifi_rail_cycle));
	PE_parse_boot_argn("wifi_pool_zero", &wifi_pool_zero, sizeof(wifi_pool_zero));
	PE_parse_boot_argn("wifi_mission_reinit", &wifi_mission_reinit, sizeof(wifi_mission_reinit));
    PE_parse_boot_argn("wifi_vendor_seq", &wifi_vendor_seq, sizeof(wifi_vendor_seq));
    PE_parse_boot_argn("wifi_vayu_seq", &wifi_vayu_seq, sizeof(wifi_vayu_seq));
	PE_parse_boot_argn("wifi_vendor_init", &wifi_vendor_init, sizeof(wifi_vendor_init));
	PE_parse_boot_argn("wifi_init_cmdid", &wifi_init_cmdid, sizeof(wifi_init_cmdid));
    PE_parse_boot_argn("wifi_mode_after", &wifi_mode_after, sizeof(wifi_mode_after));
	PE_parse_boot_argn("wifi_wmi_init_first", &wifi_wmi_init_first, sizeof(wifi_wmi_init_first));
	PE_parse_boot_argn("wifi_wmi_nowait", &wifi_wmi_nowait, sizeof(wifi_wmi_nowait));
	PE_parse_boot_argn("wifi_m3_at", &wifi_m3_at, sizeof(wifi_m3_at));
    PE_parse_boot_argn("wifi_relink", &wifi_relink, sizeof(wifi_relink));
    PE_parse_boot_argn("wifi_forced_relink", &wifi_forced_relink, sizeof(wifi_forced_relink));
    PE_parse_boot_argn("wifi_bdf_elf", &wifi_bdf_elf, sizeof(wifi_bdf_elf));
    PE_parse_boot_argn("wifi_skip_bdf", &wifi_skip_bdf, sizeof(wifi_skip_bdf));
    PE_parse_boot_argn("wifi_mem_align", &wifi_mem_align, sizeof(wifi_mem_align));
    PE_parse_boot_argn("wifi_qdss", &wifi_qdss, sizeof(wifi_qdss));
    PE_parse_boot_argn("wifi_qdss_at", &wifi_qdss_at, sizeof(wifi_qdss_at));
    PE_parse_boot_argn("wifi_qdss_size", &wifi_qdss_size, sizeof(wifi_qdss_size));
    if (wifi_qdss_size < 0x10000u) { wifi_qdss_size = 0x10000u; }
    PE_parse_boot_argn("wifi_rx_slots", &mhi_rx_slots, sizeof(mhi_rx_slots));
    PE_parse_boot_argn("wifi_db127", &wifi_db127, sizeof(wifi_db127));
	PE_parse_boot_argn("wifi_pings", &wifi_pings, sizeof(wifi_pings));
	PE_parse_boot_argn("wifi_mac", &wifi_mac, sizeof(wifi_mac));
	PE_parse_boot_argn("wifi_msa_ready", &wifi_msa_ready, sizeof(wifi_msa_ready));
    PE_parse_boot_argn("wifi_msa_post", &wifi_msa_post, sizeof(wifi_msa_post));
    PE_parse_boot_argn("wifi_scan_kb", &wifi_scan_kb, sizeof(wifi_scan_kb));
    PE_parse_boot_argn("wifi_rddm", &wifi_rddm, sizeof(wifi_rddm));
    PE_parse_boot_argn("wifi_rddm_vec", &wifi_rddm_vec, sizeof(wifi_rddm_vec));
    PE_parse_boot_argn("wifi_rddm_etb", &wifi_rddm_etb, sizeof(wifi_rddm_etb));
	PE_parse_boot_argn("wifi_msa_first", &wifi_msa_first, sizeof(wifi_msa_first));
	PE_parse_boot_argn("wifi_tail", &wifi_tail, sizeof(wifi_tail));
	PE_parse_boot_argn("wifi_msa_info", &wifi_msa_info, sizeof(wifi_msa_info));
	PE_parse_boot_argn("wifi_daemon_client", &wifi_daemon_client, sizeof(wifi_daemon_client));
	PE_parse_boot_argn("wifi_msa_try", &wifi_msa_try, sizeof(wifi_msa_try));
	PE_parse_boot_argn("wifi_cfg_topaz", &wifi_cfg_topaz, sizeof(wifi_cfg_topaz));
	PE_parse_boot_argn("wifi_cfg_noshadow", &wifi_cfg_noshadow, sizeof(wifi_cfg_noshadow));
	PE_parse_boot_argn("wifi_cfg_add13", &wifi_cfg_add13, sizeof(wifi_cfg_add13));
	PE_parse_boot_argn("wifi_cfg_dumprd", &wifi_cfg_dumprd, sizeof(wifi_cfg_dumprd));
	PE_parse_boot_argn("wifi_cal_download", &wifi_cal_download, sizeof(wifi_cal_download));
    PE_parse_boot_argn("wifi_cal_file", &wifi_cal_file, sizeof(wifi_cal_file));
    PE_parse_boot_argn("wifi_reglog", &wifi_reglog, sizeof(wifi_reglog));
    PE_parse_boot_argn("wifi_syserr", &wifi_syserr, sizeof(wifi_syserr));
	PE_parse_boot_argn("wifi_cal_report", &wifi_cal_report, sizeof(wifi_cal_report));
	PE_parse_boot_argn("wifi_cfg_vendor", &wifi_cfg_vendor, sizeof(wifi_cfg_vendor));
	PE_parse_boot_argn("wifi_cfg_shadow", &wifi_cfg_shadow, sizeof(wifi_cfg_shadow));
    PE_parse_boot_argn("wifi_no_return", &wifi_no_return, sizeof(wifi_no_return));
    PE_parse_boot_argn("wifi_m3dump", &wifi_m3dump, sizeof(wifi_m3dump));
    if (mhi_rx_slots < 8u || mhi_rx_slots > mhi_rx_slots) {
        mhi_rx_slots = mhi_rx_slots;
    }
    PE_parse_boot_argn("wifi_mem_build", &wifi_mem_build, sizeof(wifi_mem_build));
    PE_parse_boot_argn("wifi_mem_shift", &wifi_mem_shift, sizeof(wifi_mem_shift));
    PE_parse_boot_argn("wifi_mem_type", &wifi_mem_type, sizeof(wifi_mem_type));
    PE_parse_boot_argn("wifi_board_type", &wifi_board_type, sizeof(wifi_board_type));
    PE_parse_boot_argn("board_file_id_keep", &board_file_id_keep, sizeof(board_file_id_keep));
    PE_parse_boot_argn("wifi_board_strip", &wifi_board_strip, sizeof(wifi_board_strip));
    PE_parse_boot_argn("wifi_m3_info", &wifi_m3_info, sizeof(wifi_m3_info));
    PE_parse_boot_argn("wifi_tlv_report", &wifi_tlv_report, sizeof(wifi_tlv_report));
    PE_parse_boot_argn("wifi_skip_regdb", &wifi_skip_regdb, sizeof(wifi_skip_regdb));
    PE_parse_boot_argn("wifi_noregdb", &wifi_noregdb, sizeof(wifi_noregdb));
    PE_parse_boot_argn("wifi_noboard", &wifi_noboard, sizeof(wifi_noboard));
    PE_parse_boot_argn("wifi_ping", &wifi_ping, sizeof(wifi_ping));
    PE_parse_boot_argn("wifi_board_pace", &wifi_board_pace, sizeof(wifi_board_pace));
    PE_parse_boot_argn("wifi_board_elf", &wifi_board_elf, sizeof(wifi_board_elf));
    PE_parse_boot_argn("wifi_board_end", &wifi_board_end, sizeof(wifi_board_end));
    PE_parse_boot_argn("wifi_board_cap", &wifi_board_cap, sizeof(wifi_board_cap));
    PE_parse_boot_argn("board_total_constant", &board_total_constant, sizeof(board_total_constant));
    PE_parse_boot_argn("board_repeat_first", &board_repeat_first, sizeof(board_repeat_first));
    PE_parse_boot_argn("wifi_mem_real", &wifi_mem_real, sizeof(wifi_mem_real));
    PE_parse_boot_argn("wifi_a24", &wifi_a24, sizeof(wifi_a24));
	PE_parse_boot_argn("wifi_cal_done", &wifi_cal_done, sizeof(wifi_cal_done));
	PE_parse_boot_argn("wifi_ind_extra", &wifi_ind_extra, sizeof(wifi_ind_extra));
	PE_parse_boot_argn("wifi_revive", &wifi_revive, sizeof(wifi_revive));
	PE_parse_boot_argn("wifi_bdf_fixed", &wifi_bdf_fixed, sizeof(wifi_bdf_fixed));
	PE_parse_boot_argn("wifi_bdf_support", &wifi_bdf_support, sizeof(wifi_bdf_support));
	PE_parse_boot_argn("wifi_ctxdump", &wifi_ctxdump, sizeof(wifi_ctxdump));
	PE_parse_boot_argn("wifi_skip_cap", &wifi_skip_cap, sizeof(wifi_skip_cap));
	PE_parse_boot_argn("wifi_skip_m3", &wifi_skip_m3, sizeof(wifi_skip_m3));
        PE_parse_boot_argn("wifi_dump_pool", &wifi_dump_pool, sizeof(wifi_dump_pool));
        PE_parse_boot_argn("wifi_board_chunk", &wifi_board_chunk, sizeof(wifi_board_chunk));
        PE_parse_boot_argn("wifi_txn_skip", &wifi_txn_skip, sizeof(wifi_txn_skip));
    PE_parse_boot_argn("wifi_m3", &wifi_m3, sizeof(wifi_m3));
    PE_parse_boot_argn("wifi_fw", wifi_fw, sizeof(wifi_fw));
    hakiospcie_tl("wifi-pcie: begin PCIe/CNSS survey mode %u\n", mode);
    wifi_mode = mode;
    bool ok;
    if (wifi_early && !wifi_memory_reserved) {
        bool retry = wifi_early_attempted;

        wifi_early_attempted = true;
        if (wifi_dma_ready) {
            wifi_status_error = "rddm-vectors";
            if (!rddm_vec_prepare()) {
                hakiospcie_tl("wifi-pcie: continuing without the early RDDM receive vectors\n");
            }
            wifi_status_error = "radio-pool";
            ok = radio_windows_prepare();
            if (ok) {
                wifi_memory_reserved = true;
                wifi_status_error = NULL;
            }
        } else {
            wifi_status_error = "inspect";
            wifi_forced_relink = retry;
            ok = inspect();
            if (ok) { wifi_status_error = "power-root"; ok = power_root(mode); }
            wifi_forced_relink = 0;
        }
        if (!ok) {
            hakiospcie_tl("wifi-pcie: early low-memory reservation failed at %s\n",
                wifi_status_error != NULL ? wifi_status_error : "unknown");
            if (wifi_early_call) { return; }
        } else {
            hakiospcie_tl("wifi-pcie: early reservation complete; firmware waits for root\n");
            if (wifi_early_call) { return; }
        }
    }
    if (!wifi_early_call) {
        hakiospcie_tl("wifi-pcie: post-root status error %s reserved %u dma %u\n",
            wifi_status_error != NULL ? wifi_status_error : "none", wifi_memory_reserved, wifi_dma_ready);
    }
    if (wifi_memory_reserved) {
        wifi_status_error = "firmware";
        ok = firmware_probe();
        if (ok) { wifi_status_error = "mhi"; ok = mhi_probe(mode); }
        if (ok) { wifi_status_error = NULL; }
    } else if (!wifi_early) {
        ok = inspect();
        if (ok) { ok = power_root(mode); }
    }
    if (mode >= 2) {
        hakiospcie_tl("wifi-pcie: stage %u %s; networking not yet verified\n", mode, ok ? "passed" : "failed");
	hakiospcie_tl("QMI probe: vendor four record: cal %d calibration download %d ini %d cfg %d mission %d\n",
	    vs4[0], vs4[1], vs4[2], vs4[3], vs4[4]);
	hakios_qmi_step_dump();
	hakios_qmi_cfg_dump();
	hakios_qmi_ce_survey();
        if (!ok && mem_host_ready && mem_host_memory[0]) {
            /* The heap was handed over, so name the two windows rather than read
               them: a read through an uncached alias of live device memory is the
               one access that can take the machine with it, and it told us
               nothing the addresses do not. */
    if (wifi_ctxdump) {
        for (unsigned c = 20; c <= 21; c++) {
            volatile uint32_t *ctx = (void *)(dma_space.control + c * 44);

            hakiospcie_tl("ctxdump late ch%u: %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x\n",
                          c, ctx[0], ctx[1], ctx[2], ctx[3], ctx[4], ctx[5],
                          ctx[6], ctx[7], ctx[8], ctx[9], ctx[10]);
        }
        hakiospcie_tl("ctxdump ipcr tx %u/%u rx %u/%u con %u/%u/%u ret %u/%u/%u\n",
                      ipcr.tx_write, ipcr.tx_read, ipcr.rx_write, ipcr.rx_read,
                      mhi.consumed[0], mhi.consumed[1], mhi.consumed[2],
                      mhi.returned[0], mhi.returned[1], mhi.returned[2]);
    }

            hakiospcie_tl("QMI probe: the heap was at %#llx and the calibration window at %#llx\n",
                mem_host_iova[0], mem_host_iova[1]);
        }
        if (ok && mode == 24) {
            hakiospcie_tl("wifi-pcie: station offered to iOS; runtime kept until normal stop\n");
        } else {
            hakiospcie_wifi_stop();
        }
    }
}
