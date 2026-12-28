/* Part of hakios.wifi_pcie.c: ath11k Linux shim, driver probe, firmware restart and redownload (included in order). */
unsigned hakiospcie_wifi_driver_mode(void) {
    return driver_runtime.enabled ? wifi_mode : 0;
}
void *hakiospcie_wifi_driver_memory(unsigned long size, unsigned long long *iova) {
    vm_offset_t memory = 0; uint64_t address = 0;
    if (wifi_mem_real == 4) { hakiospcie_tl("wifi-pcie: radio memory: skipped by the wifi_mem_real=4 argument\n"); return NULL; }
    if (!hakiospcie_wifi_driver_mode()) { hakiospcie_tl("wifi-pcie: radio memory: not in driver mode\n"); return NULL; }
    if (driver_runtime.failed) { hakiospcie_tl("wifi-pcie: radio memory: the driver has already failed\n"); return NULL; }
    if (size > 64u * 1024 * 1024) { hakiospcie_tl("wifi-pcie: radio memory: %lu bytes is over the 64 MB this path gives\n", size); return NULL; }
    if (radio_pool_size && size <= radio_pool_size) {
        hakiospcie_tl("wifi-pcie: radio memory: %lu bytes, the window already mapped for the radio at %#llx\n", size, radio_pool_iova);
        /* The IOVA is the whole point of this call: without it the caller keeps a 0-based
         * address and hands the radio a piece of memory it cannot reach through its SMMU. */
        if (iova != NULL) { *iova = radio_pool_iova; }
        return ((void *)radio_pool_memory);
    }
    if (!dma_allocate(size, true, &memory, &address)) {
        hakiospcie_tl("wifi-pcie: radio memory: %lu bytes could not be had (dma_allocate said no)\n", size);
        return NULL;
    }
    hakiospcie_tl("wifi-pcie: radio memory: %lu bytes at %#llx\n", size, address);
    *iova = address; return (void *)memory;
}
/* the fallback path asks this before handing out the regulatory database */
int
hakiospcie_wifi_regdb_skipped(const char *bare_name)
{
	return wifi_skip_regdb && bare_name != NULL && !strcmp(bare_name, "regdb.bin");
}

const uint8_t *hakiospcie_wifi_driver_file(const char *name, uint64_t *size) {
    hakiospcie_tl("wifi-pcie: file request \"%s\"\n", name);
    /* The driver asks both ways: "ath11k/QCA6490/hw1.0/board.bin" and "QCA6490/hw1.0/firmware-2.bin". */
    static const char prefix[] = "ath11k/";
    if (!hakiospcie_wifi_driver_mode()) { hakiospcie_tl("wifi-pcie:   not in driver mode\n"); return NULL; }
    if (!strncmp(name, prefix, sizeof(prefix) - 1)) { name += sizeof(prefix) - 1; }
    if (strncmp(name, "QCA6490/hw1.0/", 14)) { hakiospcie_tl("wifi-pcie:   not under QCA6490/hw1.0/: %s\n", name); return NULL; }
    const char *file = name + 14;
    /* wifi_cal_file: the phone's driver uploads the calibration segment on every
     * boot, before the board file, and ath11k's ELF branch never asks for one.
     * Answer ath11k's cal request with the same bytes the phone sends. */
    if (wifi_cal_file && (!strcmp(file, "caldata.bin") || !strncmp(file, "cal-pci-", 8))) {
        const uint8_t *cal = hakios_image_file("fw", "cal-pci-wifi.bin", size, NULL);

        if (!cal || !*size) {
            hakiospcie_tl("wifi-pcie:   fw/cal-pci-wifi.bin: %s\n", cal ? "empty" : "not in the image");
            return NULL;
        }
        hakiospcie_tl("wifi-pcie: ath11k asks for %s and gets cal-pci-wifi.bin, %u bytes "
                      "(wifi_cal_file: the calibration segment the phone sends)\n",
                      name, (unsigned)*size);
        return cal;
    }
    /* wifi_skip_regdb: let the board data go first, to see whether the radio
     * only takes one board file before it stops answering. */
    if (wifi_skip_regdb && !strcmp(file, "regdb.bin")) {
        hakiospcie_tl("wifi-pcie:   regdb is skipped on purpose, so the board data goes first\n");
        return NULL;
    }
    /* firmware-2.bin is ath11k's own container (magic "QCOM-ATH11K-FW"): the AMSS and M3 images in one file. */
    if (strcmp(file, "board.bin") && strcmp(file, "board-2.bin") && strcmp(file, "regdb.bin") &&
        strcmp(file, "m3.bin") && strcmp(file, "bdwlan.bin") && strcmp(file, "amss.bin") &&
        strcmp(file, "firmware-2.bin")) {
        hakiospcie_tl("wifi-pcie:   %s is not one of the files we hand out\n", file);
        return NULL;
    }
    /* ath11k asks for the board data under its own name; the card's BDF is the same bytes. */
    /*
     * The vendor ships the board data as an ELF container, and this radio's
     * firmware takes it that way: ath11k picks the BDF type from the first four
     * bytes (qmi.c:2436), so an ELF here means type 1, ten chunks, and no cal
     * data afterwards. A bare .data section is what the radio ignored.
     */
    const char *stored = !strcmp(file, "board-2.bin") ? "board-2.bin" :
        !strcmp(file, "board.bin") ? (wifi_board_elf ? "bdwlan.elf" : "bdwlan.bin") : file;
    const uint8_t *data = hakios_image_file("fw", stored, size, NULL);
    if (!data || !*size || *size > 8u * 1024 * 1024) {
        hakiospcie_tl("wifi-pcie:   fw/%s: %s (%llu bytes)\n", file, data ? "too big or empty" : "not in the image",
            (unsigned long long)(size ? *size : 0));
        return NULL;
    }
    /* wifi_board_cap: hand ath11k only part of the board file, so its last
     * piece carries end=1 and the radio sees a complete transfer. */
    if (wifi_board_cap && (!strcmp(file, "board.bin") || !strcmp(file, "board-2.bin")) &&
        *size > wifi_board_cap) {
        hakiospcie_tl("wifi-pcie: ath11k gets only the first %u of %u bytes of %s\n",
            wifi_board_cap, (unsigned)*size, file);
        *size = wifi_board_cap;
    }
    hakiospcie_tl("wifi-pcie: ath11k asks for %s and gets %s, %u bytes\n", name, file, (unsigned)*size);
    return data;
}
void *hakiospcie_wifi_driver_bar(void) { return hakiospcie_wifi_driver_mode() ? (void *)bar : NULL; }
static bool driver_window(uint32_t offset, unsigned *windowed) {
    if (!hakiospcie_wifi_driver_mode() || driver_runtime.failed || !bar || (offset & 3) || offset >= 0x2000000) { return false; }
    if (offset < 0x80000) { *windowed = offset; return true; }
    uint32_t value = 0x40000000u | ((offset >> 19) & 0x3f);
    if (rd(bar, 0x310c) != value) {
        wr(bar + 0x310c, value);
        if (rd(bar, 0x310c) != value) { driver_runtime.failed = true; return false; }
    }
    *windowed = 0x80000 + (offset & 0x7ffff);
    return true;
}
static unsigned reg_read_calls, reg_write_calls;

uint32_t hakiospcie_wifi_register_read(uint32_t offset) {
    unsigned at; uint32_t value = 0;
    if (reg_read_calls < 32) {
        hakiospcie_tl("wifi-pcie: read %#x (call %u, thread %p)\n", offset, reg_read_calls, current_thread());
        reg_read_calls++;
    }
    lck_mtx_lock(&hakiospcie_window_lock);
    if (offset >= 0xfe0 && !driver_runtime.failed && bar) { radio_hold(); }
    if (driver_window(offset, &at)) { value = rd(bar, at); }
    lck_mtx_unlock(&hakiospcie_window_lock);
    return value;
}
void hakiospcie_wifi_register_write(uint32_t offset, uint32_t value) {
    unsigned at;
    if (reg_write_calls < 32) {
        hakiospcie_tl("wifi-pcie: write %#x = %#x (call %u, thread %p)\n", offset, value, reg_write_calls,
            current_thread());
        reg_write_calls++;
    }
    lck_mtx_lock(&hakiospcie_window_lock);
    if (offset >= 0xfe0 && !driver_runtime.failed && bar) { radio_hold(); }
    if (driver_window(offset, &at)) { wr(bar + at, value); }
    lck_mtx_unlock(&hakiospcie_window_lock);
}
static bool driver_receive(const uint8_t *data, unsigned length) {
    if (!length || length > 8192 + 32 || driver_runtime.queued >= 32) { return false; }
    hakiospcie_tl("QMI seq: in %u, %u bytes, head %02x %02x %02x %02x (queued %u)\n",
        ++driver_in_seq, length, length > 0 ? data[0] : 0, length > 1 ? data[1] : 0,
        length > 2 ? data[2] : 0, length > 3 ? data[3] : 0, driver_runtime.queued);
    struct hakiospcie_packet *packet = kalloc_data(sizeof(*packet) + length, Z_WAITOK | Z_ZERO);
    if (!packet) { return false; }
    packet->length = length; memcpy(packet->data, data, length);
    if (driver_runtime.last) { driver_runtime.last->next = packet; }
    else { driver_runtime.first = packet; }
    driver_runtime.last = packet; driver_runtime.queued++;
    return true;
}
static int driver_send(const void *packet, unsigned length) {
    uint8_t empty[7];
    const uint8_t *bytes = packet;
    if (wifi_mem_empty && length >= 7 && bytes[0] == 0 && bytes[3] == 0x36 && bytes[4] == 0) {
        memcpy(empty, bytes, 5);
        empty[5] = 0; empty[6] = 0;
        hakiospcie_tl("QMI probe: answering the memory request with an empty reply, not %u bytes\n", length);
        packet = empty; length = sizeof(empty);
    }
    lck_mtx_lock(&hakiospcie_mhi_lock);
    int error = !driver_runtime.enabled || driver_runtime.failed ? ENXIO : ipcr_send(packet, length) ? 0 : ENOBUFS;
    hakiospcie_tl("QMI seq: out %u, %u bytes, head %02x %02x %02x %02x, error %d\n",
        ++driver_out_seq, length, length > 0 ? bytes[0] : 0, length > 1 ? bytes[1] : 0,
        length > 2 ? bytes[2] : 0, length > 3 ? bytes[3] : 0, error);
    lck_mtx_unlock(&hakiospcie_mhi_lock);
    return error;
}
static void driver_wait(void) {
    lx_os_lock(); lx_os_sleep(&driver_runtime.wanted, 1000000); hakiospcie_lx_os_unlock();
}
/* MHI's event rings raise the last four of the radio's interrupts (radio_msi_address). */
static bool mhi_interrupts;
static volatile uint32_t mhi_arrived;
static void mhi_interrupt(void *context, uint32_t intid) {
    (void)context; (void)intid;
    mhi_arrived = 1;
    thread_wakeup((event_t)&driver_runtime.wanted);
}
static void mhi_interrupts_on(void) {
    uint64_t address = radio_msi_address();
    if (mhi_interrupts || !address || !msi_saved) { return; }
    for (unsigned v = 0; v < 4; v++) {
        if (gic_v3_spi_attach(WIFI_MSI_INTID + WIFI_MSI_MHI + v, true, mhi_interrupt, NULL) != KERN_SUCCESS) {
            hakiospcie_tl("wifi-pcie: MHI interrupt %u is not to be had: its rings are looked at every millisecond\n", v);
            return;
        }
    }
    uint32_t control = rd(config, msi_offset) >> 16;
    wr16(config + msi_offset + 2, control & ~1u);
    wr(config + msi_offset + 4, (uint32_t)address);
    if (control & 0x80) { wr(config + msi_offset + 8, (uint32_t)(address >> 32)); }
    wr16(config + msi_data_offset, WIFI_MSI_INTID + WIFI_MSI_MHI);
    wr16(config + msi_offset + 2, control | 1u);
    mhi_interrupts = true;
    hakiospcie_tl("wifi-pcie: MHI raises interrupts %u..%u\n", WIFI_MSI_INTID + WIFI_MSI_MHI, WIFI_MSI_INTID + WIFI_MSI_MHI + 3);
}
/* The worker's pause: until an interrupt; soon again while the radio is held awake, to let it go. */
static void driver_pause(bool held) {
    if (!mhi_interrupts || !radio_rests) { driver_wait(); return; }
    lx_os_lock();
    if (!mhi_arrived) { lx_os_sleep(&driver_runtime.wanted, held ? 20000000ull : 500000000ull); }
    hakiospcie_lx_os_unlock();
    mhi_arrived = 0;
}
static volatile int driver_start_result;
static void driver_worker(void *unused) {
    extern void (*zeta_before_reset)(void);
    uint64_t radio_said = mach_absolute_time();
    zeta_before_reset = hakiospcie_wifi_quiesce;
    mhi_interrupts_on();
    (void)unused;
    hakios_qrtr_deliver(ipcr.announcement, ipcr.announcement_length);
    while (driver_runtime.wanted) {
        lck_mtx_lock(&hakiospcie_mhi_lock);
        bool ok = mhi_events();
        lck_mtx_unlock(&hakiospcie_mhi_lock);
        if (!ok) { driver_runtime.failed = true; break; }
        /* QRTR callbacks can send QMI replies and take sleeping locks. Never
         * call them under the transport lock or while an RX slot is owned. */
        while (driver_runtime.first) {
            struct hakiospcie_packet *packet = driver_runtime.first;
            driver_runtime.first = packet->next;
            if (!driver_runtime.first) { driver_runtime.last = NULL; }
            driver_runtime.queued--;
            hakios_qrtr_deliver(packet->data, packet->length);
            kfree_data(packet, sizeof(*packet) + packet->length);
        }
        hakios_qrtr_poll();
        if (driver_start_result == 0 && !radio_rests && mhi_interrupts) {
            lck_mtx_lock(&hakiospcie_window_lock);
            radio_used = mach_absolute_time();
            radio_link_rests();
            radio_rests = true;
            lck_mtx_unlock(&hakiospcie_window_lock);
        }
        if (radio_rests && mach_absolute_time() - radio_said > 60 * 19200000ull) {
            radio_said = mach_absolute_time();
            hakiospcie_tl("wifi-pcie: the radio slept %u times and was woken %u times (longest %u0 us), did not answer %u times; "
                "MHI events %u, interrupts %llu\n", radio_sleeps, radio_wakes, radio_waited, radio_deaf, mhi.events,
                (unsigned long long)(gic_v3_spi_count(828) + gic_v3_spi_count(829) + gic_v3_spi_count(830) + gic_v3_spi_count(831)));
        }
        driver_pause(radio_let_go());
    }
    driver_runtime.running = false;
}
static void driver_quiesce(void) {
    if (driver_runtime.called) { hakios_lx_stop(); driver_runtime.called = false; }
    /* the worker is gone once the lx runtime stops; say so, otherwise a */
    /* cold re-attach believes it is still pumping the event ring. */
    driver_runtime.wanted = false;
    driver_runtime.running = false;
    driver_runtime.wanted = false;
    hakiospcie_lx_os_wakeup(&driver_runtime.wanted);
    for (unsigned n = 0; driver_runtime.running && n < 2000; n++) { driver_wait(); }
    lck_mtx_lock(&hakiospcie_mhi_lock);
    driver_runtime.enabled = false;
    lck_mtx_unlock(&hakiospcie_mhi_lock);
    if (driver_runtime.running) {
        /* An unjoined worker must not lose its mappings. The caller still
         * resets the endpoint; RAM is reclaimed by the next kernel boot. */
        dma_space.retain_pages = true;
        hakiospcie_tl("wifi-pcie: driver worker stop timed out; DMA pages retained\n");
        return;
    }
    if (driver_runtime.attached) { hakios_qrtr_detach(); driver_runtime.attached = false; }
    while (driver_runtime.first) {
        struct hakiospcie_packet *packet = driver_runtime.first;
        driver_runtime.first = packet->next;
        kfree_data(packet, sizeof(*packet) + packet->length);
    }
    driver_runtime.last = NULL; driver_runtime.queued = 0;
}
/* Whether the ath11k object was linked in: its lx_start() is the strong one; this weak one is only the fallback. */
bool
hakios_lx_built_in(void)
{
	extern int lx_start(void);
	return lx_start != NULL;
}

static volatile int driver_start_result = -1;   /* 0: the driver is up */

static void
driver_start_thread(void *unused)
{
	(void)unused;
	hakiospcie_tl("wifi-pcie: the ath11k thread is in lx_start()\n");
	driver_start_result = hakios_lx_start();
	hakiospcie_tl("wifi-pcie: lx_start() came back with %d\n", driver_start_result);
	wakeup((event_t)&driver_start_result);
}

static bool radio_windows_prepare(void) {
    static const unsigned off[2] = { 0u, 0x800000u };
    static const unsigned size[2] = { 6160384u, 3801088u };
    bool all = false;
    if (!radio_pool_size &&
        !(wifi_vendor_windows ?
          dma_allocate_at(WIFI_RADIO_POOL_SIZE, true, 0xa1000000ull, &radio_pool_memory, &radio_pool_iova) :
          dma_allocate(WIFI_RADIO_POOL_SIZE, true, &radio_pool_memory, &radio_pool_iova))) {
        hakiospcie_tl("QMI probe: the radio window could not be had\n");
    } else {
        if (!radio_pool_size) { radio_pool_size = WIFI_RADIO_POOL_SIZE; }
        all = true;
        for (unsigned i = 0; i < 2; i++) {
            if (off[i] + size[i] > radio_pool_size) { all = false; break; }
            mem_host_iova[i] = radio_pool_iova + off[i];
            mem_host_memory[i] = radio_pool_memory + off[i];
        }
    }
    mem_host_ready = all;
    hakiospcie_tl("QMI probe: host memory for the radio: %s %#llx and %#llx (pool %#llx)\n",
        all ? "mapped" : "not all mapped", (unsigned long long)mem_host_iova[0],
        (unsigned long long)mem_host_iova[1], (unsigned long long)radio_pool_iova);
    return all;
}

static bool driver_probe(void) {
    /* A line that names this build, so a screenshot cannot be of an older kernel. */
    hakiospcie_tl("wifi-pcie: stage 22 of the kernel built %s %s (ath11k %s)\n", __DATE__, __TIME__,
        hakios_lx_built_in() ? "linked in" : "NOT linked in");
    if (!ipcr.announcement_length || !hakios_qrtr_attach(driver_send)) { return false; }
    /* The radio asks for host memory in the middle of the handshake; handing it
       addresses we own means mapping them here, before any QMI traffic, not
       while a reply is on its way out. */
    /* wifi_mem_real is 1 (map and hand over), 2 (map but hand over the unmapped
       fallback, which separates a bad mapping from the radio writing into it) or
       0 (do not map at all). */
    if (wifi_mem_real && !mem_host_ready) { radio_windows_prepare(); }
    driver_runtime.attached = driver_runtime.enabled = driver_runtime.wanted = driver_runtime.running = true;
    if (hakiospcie_lx_os_thread("lemonade-mhi", driver_worker, NULL)) {
        driver_runtime.running = false; return false;
    }
    driver_runtime.called = true;
    /* ath11k waits for the firmware inside lx_start(); on this machine that wait can be endless, and the boot thread
       must not go with it. Ninety seconds is more than the driver's own sixty-second deadline. */
    driver_start_result = -1;
    /* HAKIOS: ask the radio to trace before the driver runs.  Whatever it says about the WMI that
       never starts is then in the buffer by the time this stage gives up at 40 s, which is the only
       place it can be heard: its HTC accepts our frames and its WMI never answers. */
    if (wifi_qdss) {
        hakiospcie_tl("wifi-pcie: QDSS is wanted (%u): the WLFW service is at node %u port %u\n",
            wifi_qdss, ipcr.service_node, ipcr.service_port);
        if (wifi_qdss & 1u) { qmi_qdss_ask(ipcr.service_node, ipcr.service_port); }
    }
    hakiospcie_tl("wifi-pcie: starting ath11k on a thread of its own\n");
    if (hakiospcie_lx_os_thread("ath11k-start", driver_start_thread, NULL)) {
        hakiospcie_tl("wifi-pcie: the thread could not be made; the stage stops here\n");
        return false;
    }
    /* lx_os_sleep() here came back at once (its clock is not running this early), so the wait is a plain delay. */
    for (unsigned i = 0; i < 900 && driver_start_result < 0; i++) {
        delay(100000);
    }
    int result = driver_start_result;
    if (result < 0) {
        scan_radio_words(200);
        hakiospcie_tl("wifi-pcie: ath11k has not come back from its start after 90 s; the stage stops here\n");
        return false;
    }
    bool ok = result == 0 && !driver_runtime.failed && mhi_dma_ok();
    hakiospcie_tl("wifi-pcie: ath11k driver result %d transport_failed %u FSR %#x global %#x\n",
        result, driver_runtime.failed, rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    if (!ok) {
        /* A capability request is the cheapest thing the firmware answers:
           an empty body, no transaction state on our side. If this comes back
           the radio is alive and it is the memory reply it objected to. */
        hakiospcie_tl("QMI probe: the memory handshake failed; asking the firmware whether it still speaks\n");
        scan_radio_words(200);
        dump_m3(0x1d00000ull, 0x4000);
        dump_m3(0xa1d00000ull, 0x4000);
        qmi_qdss_dump();
        static const uint8_t ping[] = {0x00, 0x77, 0x00, 0x24, 0x00, 0x00, 0x00};
        hakiospcie_tl("QMI probe: sending a capability request, the cheapest thing it always answers\n");
        int sent = ipcr_send(ping, sizeof(ping)) ? 0 : ENOBUFS;
        hakiospcie_tl("QMI probe: it left with %d; waiting three seconds for any answer\n", sent);
        for (unsigned waited = 0; waited < 30; waited++) {
                delay(100000);
                if ((waited % 5) == 4) {
                        hakiospcie_tl("QMI probe: %u.%u s after the question: BHI %#x BHIE %#x EE %#x\n",
                            (waited + 1) / 10, (waited + 1) % 10, rd(bar, 0x28), rd(bar, 0x224), rd(bar, 0x128));
                }
        }
        hakiospcie_tl("QMI probe: after the wait, MHI BHI %#x BHIE %#x EE %#x\n",
            rd(bar, 0x28), rd(bar, 0x224), rd(bar, 0x128));
        if (wifi_revive) {
            /* HAKIOS: does the radio come back if the transport is started over?
               If it does, the ten-frame stop is per-session state, not a dead task. */
            hakiospcie_tl("QMI probe: revive: stopping both channels first\n");
            bool stopped21 = ipcr_stop_command(21);
            bool stopped20 = ipcr_stop_command(20);
            hakiospcie_tl("QMI probe: revive: stop21 %d stop20 %d\n", stopped21, stopped20);
            hakiospcie_tl("QMI probe: revive: reprogramming and restarting both channels\n");
            for (unsigned channel = 20; channel <= 21; channel++) {
                vm_offset_t context = dma_space.control + channel * 44;
                uint64_t base = WIFI_MHI_IOVA + (channel == 20 ? 0x3600 : 0x3800);
                wr(context, 1u | (2u << 8)); wr(context + 4, channel == 20 ? 1 : 2); wr(context + 8, 1);
                mhi_context_address(context, 12, base);
                mhi_context_address(context, 20, (channel == 20 ? 32u : mhi_rx_slots) * 16);
                mhi_context_address(context, 28, base);
                mhi_context_address(context, 36, base);
            }
            for (unsigned i = 0; i < mhi_rx_slots; i++) {
                volatile struct hakiospcie_mhi_element *tre = (void *)(dma_space.control + 0x3800 + i * 16);
                tre->pointer = WIFI_MHI_IOVA + MHI_IPCR_RX + i * MHI_IPCR_RX_MTU;
                tre->word0 = MHI_IPCR_RX_MTU; tre->word1 = (2u << 16) | (1u << 9);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            ipcr.rx_read = 0; ipcr.rx_write = mhi_rx_slots - 1;
            ipcr.command_next = 0; ipcr.tx_write = 0; ipcr.tx_read = 0;
            bool started20 = ipcr_start_command(20);
            bool started21 = ipcr_start_command(21);
            mhi_context_address(dma_space.control + 21 * 44, 28,
                WIFI_MHI_IOVA + 0x3800 + (mhi_rx_slots - 1) * 16);
            mhi_write_address(mhi.channel_db + 21 * 8,
                WIFI_MHI_IOVA + 0x3800 + (mhi_rx_slots - 1) * 16);
            struct hakiospcie_qrtr_control hello = {2, {0}};
            bool helloed = ipcr_qrtr_send(2, QRTR_CONTROL_PORT, 0xffffffffu,
                QRTR_CONTROL_PORT, &hello, sizeof(hello));
            hakiospcie_tl("QMI probe: revive: start20 %d start21 %d hello %d\n",
                started20, started21, helloed);
            unsigned before = ipcr.rx_packets;
            for (unsigned i = 0; i < 20; i++) { if (!mhi_events()) { break; } pause_us(100000); }
            hakiospcie_tl("QMI probe: revive: after two seconds rx %u (was %u) services %u WLFW %u\n",
                ipcr.rx_packets, before, ipcr.services, ipcr.service_port != 0);
            bool answered = ipcr_qmi_request(0x24, NULL, 0);
            hakiospcie_tl("QMI probe: revive: capability answered %d result %u error %u\n",
                answered, ipcr.response_result, ipcr.response_error);
        }
        /* Did the radio write anything into the buffer it was told to use, and
           did the SMMU see a translation fault on the way?  The two addresses
           are the ones ath11k's own reply named (0xa6000000 + 0x11b00 and
           0xa6000000 + 0x5f1b00), which is where the firmware keeps its DDR
           heap and its calibration data when it accepts the host memory. */
        {
            static const uint64_t asked[2] = { 0xa6011b00ull, 0xa65f1b00ull };
            for (unsigned n = 0; n < dma_space.allocation_count; n++) {
                vm_offset_t cached = dma_space.allocations[n].cached != 0 ?
                    dma_space.allocations[n].cached : dma_space.allocations[n].uncached;
                unsigned size = dma_space.allocations[n].size;
                uint64_t iova = dma_space.allocations[n].iova;
                if (!cached || !size || size < 8 * 4) { continue; }
                for (unsigned i = 0; i < 2; i++) {
                    if (asked[i] < iova || asked[i] >= iova + size) { continue; }
                    volatile const uint32_t *w =
                        (volatile const uint32_t *)(cached + (vm_offset_t)(asked[i] - iova));
                    hakiospcie_tl("QMI probe: the buffer at %#llx holds %08x %08x %08x %08x %08x %08x %08x %08x\n",
                        asked[i], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                }
                if (size >= 45u << 20) {
                    volatile const uint32_t *base = (volatile const uint32_t *)cached;
    dump_m3(0x1d00000ull, 0x4000);
    dump_m3(0xa1d00000ull, 0x4000);
                    hakiospcie_tl("QMI probe: the whole buffer %#llx starts %08x %08x %08x %08x\n",
                        iova, base[0], base[1], base[2], base[3]);
                    if (wifi_dump_pool) {
                        unsigned hits = 0;
                        for (unsigned off = 0; off + 4 <= (8u << 20) && hits < 4; off += 4) {
                            if (base[off / 4] == 0x464c457fu) {
                                hakiospcie_tl("QMI probe: the pool holds an ELF header at %#llx\n",
                                    iova + off);
                                hits++;
                            }
                        }
                        hakiospcie_tl("QMI probe: the pool scan found %u ELF headers in its first 8 MB\n", hits);
                        {
                            unsigned pages = 0, first = 0, last = 0;
                            for (unsigned page = 0; page < (8u << 20) / 4096; page++) {
                                unsigned seen = 0;
                                for (unsigned w = 0; w < 4096 / 4 && !seen; w += 8) {
                                    if (base[page * 1024 + w]) { seen = 1; }
                                }
                                if (seen) {
                                    if (!first) { first = page; }
                                    last = page; pages++;
                                }
                            }
                            hakiospcie_tl("QMI probe: pool pages %u of %u dirty, first %u last %u\n",
                                pages, (8u << 20) / 4096, first, last);
                            hakiospcie_tl("QMI probe: pool head %08x %08x %08x %08x %08x %08x %08x %08x"
                                " | %08x %08x %08x %08x %08x %08x %08x %08x\n",
                                base[0], base[1], base[2], base[3], base[4], base[5], base[6], base[7],
                                base[8], base[9], base[10], base[11], base[12], base[13], base[14], base[15]);
                        }
                        if (size >= (8u << 20) + 16) {
                            volatile const uint32_t *cal =
                                (volatile const uint32_t *)(cached + (8u << 20));
                            hakiospcie_tl("QMI probe: the calibration window %#llx starts %08x %08x %08x %08x\n",
                                iova + (8u << 20), cal[0], cal[1], cal[2], cal[3]);
                            for (unsigned off = 0; off + 4 <= (4u << 20); off += 4) {
                                if (cal[off / 4] == 0x464c457fu) {
                                    hakiospcie_tl("QMI probe: the calibration window holds an ELF header at %#llx\n",
                                        iova + (8u << 20) + off);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (wifi_m3_memory && wifi_m3_size) {
                volatile const uint32_t *dump = (volatile const uint32_t *)wifi_m3_memory;
                unsigned non_zero = 0, words = wifi_m3_size / 4u;
                hakiospcie_tl("QMI probe: the dump area %#llx starts %08x %08x %08x %08x %08x %08x %08x %08x\n",
                    wifi_m3_address, dump[0], dump[1], dump[2], dump[3], dump[4], dump[5], dump[6], dump[7]);
                for (unsigned w = 0; w < words; w++) { if (dump[w]) { non_zero++; } }
                hakiospcie_tl("QMI probe: the dump area holds %u non-zero words of %u\n", non_zero, words);
            }
            {
                vm_offset_t c20 = dma_space.control + 20 * 44;
                vm_offset_t c21 = dma_space.control + 21 * 44;
                hakiospcie_tl("QMI probe: IPCR ledger ch20 rp %#llx wp %#llx len %u | "
                    "ch21 rp %#llx wp %#llx len %u | host tx write %u read %u rx read %u write %u\n",
                    rd64(c20 + 28), rd64(c20 + 36), rd(c20, 20),
                    rd64(c21 + 28), rd64(c21 + 36), rd(c21, 20),
                    ipcr.tx_write, ipcr.tx_read, ipcr.rx_read, ipcr.rx_write);
            }
            hakiospcie_tl("QMI probe: SMMU fault status %#x far %#llx, MHI status %#x EE %#x\n",
                rd(dma_space.cb, 0x58), rd64(dma_space.cb + 0x60), rd(bar, 0x12c), rd(bar, 0x128));
            for (unsigned i = 8; i < 20; i++) {
                volatile struct hakiospcie_mhi_element *tre = (void *)(dma_space.control + 0x3800 + i * 16);
                hakiospcie_tl("QMI probe: rx ring slot %u word0 %#x word1 %#x pointer %#llx\n",
                    i, tre->word0, tre->word1, (unsigned long long)tre->pointer);
            }
            hakiospcie_tl("QMI probe: rx ring later slot 20 word0 %#x word1 %#x pointer %#llx, "
                "slot 40 word0 %#x pointer %#llx\n",
                ((volatile struct hakiospcie_mhi_element *)(void *)(dma_space.control + 0x3800 + 20 * 16))->word0,
                ((volatile struct hakiospcie_mhi_element *)(void *)(dma_space.control + 0x3800 + 20 * 16))->word1,
                (unsigned long long)((volatile struct hakiospcie_mhi_element *)(void *)(dma_space.control + 0x3800 + 20 * 16))->pointer,
                ((volatile struct hakiospcie_mhi_element *)(void *)(dma_space.control + 0x3800 + 40 * 16))->word0,
                (unsigned long long)((volatile struct hakiospcie_mhi_element *)(void *)(dma_space.control + 0x3800 + 40 * 16))->pointer);

        }
    }
    if (ok) { hakiospcie_tl("wifi-pcie: stage 22 QCA6490 major-1 ath11k startup completed\n"); }
    return ok;
}
/* HAKIOS: after the off the firmware stops servicing MHI as well as QMI, so a
 * channel rebuild cannot bring it back. Do what the cold boot does in stages
 * 17-20, without touching PCIe, PHY or power: MHI reset, BHI prefix transfer,
 * MHI contexts and M0, BHIE full image, then the IPCR handshake. */
static bool power_root(unsigned step);

static bool mhi_probe(unsigned step);
static bool power_root(unsigned step);

unsigned
hakios_qmi_full_restart_wanted(void)
{
    return (wifi_full_restart);
}

/* Cold re-attach: stop restores every register we saved and drops WLAN_EN, so
 * the endpoint loses power; power_root(16) then brings rails, clocks, resets,
 * PARF, the PHY, the link, the endpoint config, the SMMU and the windows back
 * from scratch, and mhi_probe(20) loads the firmware and opens IPCR. */
int
hakios_qmi_full_restart(void)
{
    restart_keep = 1;
    if (wifi_reglog) { reg_log_all = 1; reg_log_writes = 0; }   /* hakios-reglog-knob */
    hakiospcie_tl("QMI probe: the second boot's register log begins (EE %#x)\n", rd(bar, 0x128));
    if (!dma_space.owned) { return 0; }
    qmi_second_boot = true;
    hakiospcie_tl("QMI probe: second boot host_cap cal_done %u\n", hakios_qmi_cal_done());
    /* The vendor requests an MHI reset before cutting endpoint power. Waiting
     * for READY and clearing BHI_INTVEC prevents the old DMA state surviving. */
    if (wifi_syserr) {
        hakiospcie_tl("QMI probe: MHI reset before the power cycle: ctrl %#x status %#x ee %#x BHI %#x\n",
            rd(bar, 0x38), rd(bar, 0x48), rd(bar, 0x128), rd(bar, 0x12c));
        wr(bar + 0x38, rd(bar, 0x38) | 2u);
        unsigned reset_waits = 0;
        while ((rd(bar, 0x38) & 2u) && reset_waits < 1000) {
            pause_us(1000);
            reset_waits++;
        }
        wr(bar + 0x120, 0);
        unsigned ready_waits = 0;
        uint32_t ee = rd(bar, 0x128);
        if (ee != 0u && ee != 5u && ee != 6u) {
            while (!(rd(bar, 0x48) & 1u) && ready_waits < 1000) {
                pause_us(1000);
                ready_waits++;
            }
        }
        hakiospcie_tl("QMI probe: MHI reset complete: reset_waits %u ready_waits %u ctrl %#x status %#x ee %#x BHI %#x intvec %#x\n",
            reset_waits, ready_waits, rd(bar, 0x38), rd(bar, 0x48), rd(bar, 0x128),
            rd(bar, 0x12c), rd(bar, 0x120));
    }
    if (wifi_relaunch) {
        /* The vendor stack never touches PERST between its two firmware boots:
         * it writes MHICTRL 0x402 (bit 10 | bit 1), drains the doorbells and
         * clears BHICTRL, then sends the prefix over the still-live link. */
        hakiospcie_tl("QMI probe: relaunching the firmware over the live link: ctrl %#x status %#x ee %#x BHI %#x\n",
            rd(bar, 0x38), rd(bar, 0x48), rd(bar, 0x128), rd(bar, 0x100));
        mhi_write_address(mhi.channel_db + 20 * 8, 0);
        mhi_write_address(mhi.channel_db + 21 * 8, 0);
        mhi_write_address(mhi.channel_db + 127 * 8, 0);
        pause_us(1000);
        wr(bar + 0x38, 0x402u);
        /* The vendor's relaunch writes 0x402 and then goes on to the BHI prefix
         * 400 ms later, so the device has to reach PBL (EE 0) on its own. Poll
         * for it instead of sampling once after 5 ms. */
        for (unsigned i = 0; i < 100; i++) {
            hakiospcie_tl("QMI probe: relaunch +%u ms: ctrl %#x status %#x ee %#x BHI %#x\n",
                i * 10, rd(bar, 0x38), rd(bar, 0x48), rd(bar, 0x128), rd(bar, 0x100));
            if ((rd(bar, 0x128) & 0x3fu) == 0u) { break; }
            pause_us(10000);
        }
        wr(bar + 0x100, 0);
        pause_us(1000);
        hakiospcie_tl("QMI probe: after the BHICTRL clear: ctrl %#x status %#x ee %#x BHI %#x\n",
            rd(bar, 0x38), rd(bar, 0x48), rd(bar, 0x128), rd(bar, 0x100));
        /* The reset bit written above must be released, otherwise the device
         * never leaves the reset state: the vendor's own trace ends its
         * relaunch by writing 0x200 into MHICTRL. */
        wr(bar + 0x38, 0x200u);
        for (unsigned r = 0; r < 300; r++) {
            if (rd(bar, 0x48) & 1u) { break; }
            pause_us(1000);
        }
        hakiospcie_tl("QMI probe: after the reset release: ctrl %#x status %#x ee %#x BHI %#x\n",
            rd(bar, 0x38), rd(bar, 0x48), rd(bar, 0x128), rd(bar, 0x100));
        goto after_power;
    }
    if (wifi_keep_pool) {
        hakiospcie_tl("QMI probe: the pool and its two windows are kept across the re-attach\n");
    }
    hakiospcie_tl("QMI probe: taking the station down for a cold re-attach\n");
    qrtr_keep_ports = true;
    hakiospcie_wifi_stop();
    /* The SoC core is not power cycled by PERST. WLAN_EN on GPIO 64 is what
     * gates its own supply switch, so drive it low explicitly (stop only
     * restored the pin, which leaves the net to its pull) and hold the station
     * dark long enough for the switch to discharge. */
    wr(pins + 64 * 0x1000, (rd(pins, 64 * 0x1000) & ~0x3ffu) | 0x303);
    wr(pins + 64 * 0x1000 + 4, rd(pins, 64 * 0x1000 + 4) & ~2u);
    pause_us(3000000);
    hakiospcie_tl("QMI probe: WLAN_EN held low for 3000 ms (level %#x)\n",
        rd(pins, 64 * 0x1000 + 4) & 2u);
    if (wifi_rail_cycle) {
        /* The SoC core only resets when its own rails fall; PERST and WLAN_EN
         * do not touch it, which is why the second firmware boot aborted into
         * EE 3. Drop the six stage-9 rails and the two PCIe rails for a second,
         * then let power_root() vote them back up. */
        static const struct { const char *name; unsigned mv; } cycle[] = {
            { "smpc1", 1880 }, { "smpb12", 1350 }, { "smpe2", 950 }, { "smpb11", 950 },
            { "smpb10", 1800 }, { "ldoe7", 2800 }, { "ldob5", 880 }, { "ldob6", 1200 },
        };
        unsigned off = 0;
        for (unsigned i = 0; i < sizeof(cycle) / sizeof(cycle[0]); i++) {
            if (hakiospcie_radio_supply_off(cycle[i].name, cycle[i].mv)) { off++; }
        }
        hakiospcie_tl("QMI probe: %u of 8 WLAN rails dropped for the power cycle\n", off);
        pause_us(1000000);
    }
    wifi_forced_relink = 1;
    /* stage 16 is the deliberate guard-page probe: it leaves the BHI engine in
     * a failed-transfer state, after which it refuses a real image (EE stays 0).
     * The SMMU ownership was already proven at cold boot, so stop at 15. */
    bool up = power_root(15);
    wifi_forced_relink = 0;
    hakiospcie_tl("QMI probe: the cold re-attach came back %u\n", up);
    if (!up) { return 0; }
    restart_keep = 0;
after_power:
    /* The vendor's second cycle runs a fresh QMI session: the one-shot
     * injections must be armed again, otherwise the firmware never sees
     * its 0x33 before the wlan config (mission was refused without it on
     * the first boot). */
    mac_done = 0;   /* re-armed for the second boot */
/* the second boot must not inherit the first session's cursors */
memset(&ipcr, 0, sizeof(ipcr));
hakiospcie_tl("wifi-pcie: ipcr state cleared for the second boot\n");
	/* Every one-shot extra below fired on the first boot; the second boot needs
	 * its own copy (the vendor sends MSA ready/info again on its second cycle). */
	tail_done = 0;
	msa_first_done = 0;
	msa_info_done = 0;
	msa_done = 0;
	calrep_done = 0;
	cal_download_done = 0;
	hakiospcie_tl("wifi-pcie: the one-shot QMI extras are armed again for the second boot\n");

    /* a freshly powered endpoint is at EE 0; the 512 KB BHI prefix is what
     * moves it to EE 1 (SBL), which mhi_ready() insists on */
    /* stage 16's guard probe leaves a deliberate translation fault recorded
     * in this context; clear it (write one to the fault bits) so the BHI
     * transfer is not refused by the stale fault. */
    uint32_t fsr = rd(dma_space.cb, 0x58);
    if (fsr & WIFI_FSR_FAULT) {
        hakiospcie_tl("QMI probe: clearing the stale context fault %#x before the BHI prefix\n", fsr);
        wr(dma_space.cb + 0x58, fsr & WIFI_FSR_FAULT);
    }
    uint32_t gfsr = rd(dma_space.mmio, 0x48);
    if (gfsr) {
        hakiospcie_tl("QMI probe: clearing the stale SMMU global fault %#x\n", gfsr);
        wr(dma_space.mmio + 0x48, gfsr);
    }
    /* The stop freed every DMA allocation, the 45 MB radio pool included, so
     * the firmware's DDR windows are unmapped and the pool pointer dangles.
     * Give the second boot its own fresh pool at the same two windows. */
    bool windows = true;
    if (wifi_keep_pool) {
        hakiospcie_tl("QMI probe: the radio windows after the re-attach: kept at %#llx\n",
            (unsigned long long)radio_pool_iova);
    } else {
        radio_pool_size = 0; mem_host_ready = 0;
        radio_pool_memory = 0; radio_pool_iova = 0;
        windows = radio_windows_prepare();
        hakiospcie_tl("QMI probe: the radio windows after the re-attach: %s\n",
            windows ? "fresh" : "failed");
    }
    if (dma_space.extra) {
        memset((void *)dma_space.extra, 0, WIFI_MHI_SIZE);
        if (!dma_space.extra_physical) { dma_flush(dma_space.extra, WIFI_MHI_SIZE); }
        hakiospcie_tl("QMI probe: the kept arena is zeroed again (%u bytes)\n", (unsigned)WIFI_MHI_SIZE);
    }
    if (wifi_pool_zero && radio_pool_memory != 0) {
        /* The firmware keeps its BDF, its heap and its own runtime state in the
         * two DDR windows respond_mem hands it. A second boot that sees the
         * previous run's state aborts into RDDM, so give it a fresh DDR. */
        memset((void *)radio_pool_memory, 0, 0x980000);
        hakiospcie_tl("QMI probe: the radio's first %u bytes are zeroed for a fresh DDR\n", 0x980000u);
    }
    if (windows) {
        hakios_qmi_cal_restore();
    }
    hakiospcie_tl("QMI probe: re-sending the BHI prefix after the re-attach: EE %#x\n",
        rd(bar, 0x128));
    if (!firmware_probe()) {
        hakiospcie_tl("QMI probe: the BHI prefix did not take after the re-attach: EE %#x\n",
            rd(bar, 0x128));
        return 0;
    }
    hakiospcie_tl("QMI probe: the BHI prefix is in: EE %#x status %#x; loading the full image\n",
        rd(bar, 0x128), rd(bar, 0x12c));
    hakiospcie_tl("QMI probe: MHI preconditions: ctrl 0x38 %#x status 0x48 %#x ee 0x128 %#x dma %u\n",
        rd(bar, 0x38), rd(bar, 0x48), rd(bar, 0x128), dma_space.control != 0);
    bool reattached = mhi_probe(20);
    /* Watch the second boot settle: a firmware that aborts here reports it
     * through the execution environment and the BHI status word. */
    for (unsigned i = 0; i < 20; i++) {
        hakiospcie_tl("QMI probe: second boot +%u ms: EE %#x MHISTATUS %#x BHISTATUS %#x BHIEXEC %#x BHICTRL %#x FSR %#x\n",
            i * 100, rd(bar, 0x128), rd(bar, 0x48), rd(bar, 0x12c), rd(bar, 0x224),
            rd(bar, 0x100), rd(dma_space.cb, 0x58));
        pause_us(100000);
    }
    if (!reattached) {
        hakiospcie_tl("QMI probe: the firmware load or the IPCR handshake failed\n");
        return 0;
    }
    /* start a pump thread unconditionally: the teardown leaves the flag set. */
    {
        driver_runtime.wanted = true;
        driver_runtime.failed = false;
        driver_runtime.running = true;
        if (hakiospcie_lx_os_thread("wifi-mhi-again", driver_worker, NULL)) {
            hakiospcie_tl("wifi-pcie: the MHI event pump runs again for the second boot\n");
        }
    }
    /* The stop path detaches the QRTR router and the QMI transport; the second
     * boot needs them back before anything can be sent. */
    if (qrtr_send_saved != NULL && hakios_qrtr_attach(qrtr_send_saved)) {
        hakiospcie_tl("wifi-pcie: the QRTR router is attached again for the second boot\n");
    }
    if (ipcr.service_port != 0) {
        hakios_qmi_adopt_peer(ipcr.service_node, ipcr.service_port);
        hakiospcie_tl("wifi-pcie: the QMI session follows the radio to node %u port %#x\n",
            ipcr.service_node, ipcr.service_port);
    }
    qrtr_keep_ports = false;
    hakiospcie_tl("QMI probe: the station is up again: EE %#x WLFW %u rx %u\n",
        rd(bar, 0x128), ipcr.service_port != 0, ipcr.rx_packets);
    return 1;
}

int
hakios_qmi_redownload(void)
{
	if (!dma_space.owned || !bar) { return 0; }
#define REVIVE_STATE(tag) hakiospcie_tl("QMI probe: %s: EE %#x MHIstatus %#x MHICTRL %#x BHICTRL %#x BHISTATUS %#x BHIEXEC %#x\n", \
	tag, rd(bar, 0x128), rd(bar, 0x48), rd(bar, 0x38), rd(bar, 0x100), rd(bar, 0x12c), rd(bar, 0x128))
	REVIVE_STATE("before the re-download");
	uint32_t bhic = rd(bar, 0x100);
	wr(bar + 0x100, bhic & ~1u);
	pause_us(1000);
	REVIVE_STATE("BHICTRL low");
	wr(bar + 0x38, rd(bar, 0x38) | 2u);
	pause_us(1000);
	REVIVE_STATE("MHICTRL reset");
	wr(bar + 0x100, bhic | 1u);
	pause_us(1000);
	REVIVE_STATE("BHICTRL high");
	wr(bar + 0x100, bhic & ~1u);
	wr(bar + 0x38, rd(bar, 0x38) & ~2u);
	pause_us(2000);
	REVIVE_STATE("after the resets");
	if (rd(bar, 0x128) != 0 && wifi_relink && perst_saved) {
		/* The execution environment only clears on a PERST, and after a PERST
		 * the root complex has to be brought up again from stage 5. Replay
		 * the root bring-up with the two safety guards lifted, stop at
		 * stage 10 (link up), then redo the firmware load as stages 17-20 do. */
		hakiospcie_tl("QMI probe: raising PERST and replaying the root bring-up\n");
		wr(pins + 94 * 0x1000 + 4, perst_io & ~2u);
		pause_us(20000);
		wifi_forced_relink = 1;
		bool relinked = power_root(10);
		if (!relinked) {
			/* Stage 10 only waits half a second for the link. Give the
			 * endpoint longer and nudge the LTSSM enable as we go. */
			for (unsigned i = 0; i < 200; i++) {
				change_parf(0x1b0, rd(parf, 0x1b0) | (1u << 8));
				pause_us(10000);
				if ((rd(dbi, 0xf28) & (1u << 10)) && (rd(dbi, 0x80) & (1u << 29))) {
					relinked = true; break;
				}
			}
			hakiospcie_tl("QMI probe: the long link wait came back %u ELBI %#x status %#x\n",
			    relinked, rd(dbi, 0xf28), rd(dbi, 0x80));
		}
		hakiospcie_tl("QMI probe: the root bring-up came back %u: EE %#x chip %#x link %#x\n",
		    relinked, rd(bar, 0x128), rd(bar, 0x224), rd(dbi, 0x80));
		wifi_forced_relink = 0;
		if (!relinked) {
			hakiospcie_tl("QMI probe: the root did not come back after the PERST\n");
			return 0;
		}
	}
	if (rd(bar, 0x128) != 0) {
		hakiospcie_tl("QMI probe: the firmware did not fall back into the boot loader\n");
		return 0;
	}
#undef REVIVE_STATE
	if (!firmware_probe()) {
		hakiospcie_tl("QMI probe: the BHI prefix transfer failed\n");
		return 0;
	}
	if (!mhi_ready()) {
		hakiospcie_tl("QMI probe: the MHI contexts did not come up\n");
		return 0;
	}
	if (!mhi_full_firmware()) {
		hakiospcie_tl("QMI probe: the full firmware image failed\n");
		return 0;
	}
	if (!ipcr_probe(20)) {
		hakiospcie_tl("QMI probe: the IPCR handshake failed after the re-download\n");
		return 0;
	}
	hakiospcie_tl("QMI probe: the firmware is back: EE %#x WLFW %u instance %u rx %u\n",
	    rd(bar, 0x128), ipcr.service_port != 0, ipcr.service_instance, ipcr.rx_packets);
	return 1;
}

