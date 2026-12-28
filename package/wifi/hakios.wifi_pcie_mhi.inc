/* Part of hakios.wifi_pcie.c: MHI/IPCR message paths, calibration and trace helpers (included in order). */
/* Polling first: PCI MSI targets an owned mailbox, without a CPU IRQ handler.
 * Device-written ring pointers and
 * records live in the uncached control alias; MMIO doors use high-then-low. */
static struct {
    unsigned channel_db, event_db, consumed[3], returned[3], events, m0_events, ee_events;
    bool m0_seen, mission_seen;
} mhi;
static const unsigned mhi_ring_offset[3] = {0x3000, 0x2000, 0x3200};
/* HAKIOS: the firmware stops driving its receive channel after 10 messages while
 * the host still has buffers free. Its event ring may be the smaller legacy size,
 * so try 32 entries for every ring instead of 256 for the middle one. */
static const unsigned mhi_ring_count[3] = {32, 32, 32};
static void mhi_write_address(unsigned offset, uint64_t value) {
    wr(bar + offset + 4, value >> 32); wr(bar + offset, value);
}
static bool mhi_dma_ok(void) {
    uint32_t fsr = rd(dma_space.cb, 0x58), global = rd(dma_space.mmio, 0x48);
    if (!(fsr & WIFI_FSR_FAULT) && !global) { return true; }
    hakiospcie_tl("wifi-pcie: MHI DMA fault FSR %#x FAR %#llx global %#x\n", fsr, rd64(dma_space.cb + 0x60), global);
    return false;
}
#define MHI_IPCR_MTU 32768u
#define MHI_IPCR_RX 0x600000u
/* HAKIOS: the radio stops answering after 12 received frames with 32 x 32 KB
 * receive buffers. Publish more, smaller buffers and see whether that wall moves. */
#define MHI_IPCR_RX_MTU 16384u
#define MHI_IPCR_RX_SLOTS 64u
static unsigned wifi_m3dump = 0;  /* read the M3 dump buffer after a failure */
static unsigned wifi_no_return;  /* leak the receive slot instead of giving it back */
/* HAKIOS: the wlan config exactly as the vendor stack sends it (575
 * bytes): host version 2.0.8.24D, nine CE pipes (pipe 2 with a 3200
 * byte maximum), sixteen service entries, nine shadow registers and
 * thirty-three shadow v2 addresses. */
static const unsigned char vendor_wlan_cfg[575] = {
	0x00, 0x15, 0x00, 0x23, 0x00, 0x38, 0x02, 0x10, 0x09, 0x00, 0x32, 0x2e, 0x30, 0x2e, 0x38, 0x2e,
	0x32, 0x34, 0x44, 0x11, 0xb5, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x20,
	0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x80, 0x0c, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00,
	0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06,
	0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x20,
	0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0xc1, 0x00, 0x10, 0x04,
	0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x04, 0x01, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03,
	0x00, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01,
	0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03,
	0x00, 0x00, 0x00, 0x03, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
	0x03, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x05,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x13,
	0x25, 0x00, 0x09, 0x00, 0x00, 0x3c, 0x00, 0x03, 0x00, 0x3c, 0x00, 0x04, 0x00, 0x3c, 0x00, 0x05,
	0x00, 0x3c, 0x00, 0x07, 0x00, 0x3c, 0x00, 0x01, 0x00, 0x40, 0x00, 0x02, 0x00, 0x40, 0x00, 0x07,
	0x00, 0x40, 0x00, 0x08, 0x00, 0x40, 0x00, 0x14, 0x85, 0x00, 0x21, 0x34, 0xb0, 0xa3, 0x00, 0x3c,
	0xb0, 0xa3, 0x00, 0x44, 0xb0, 0xa3, 0x00, 0x4c, 0xb0, 0xa3, 0x00, 0x64, 0xb0, 0xa3, 0x00, 0x28,
	0xb0, 0xa3, 0x00, 0x20, 0xb0, 0xa3, 0x00, 0x7c, 0xb0, 0xa3, 0x00, 0x00, 0x60, 0xa4, 0x00, 0x08,
	0x60, 0xa4, 0x00, 0x10, 0x60, 0xa4, 0x00, 0x18, 0x60, 0xa4, 0x00, 0x34, 0x60, 0xa4, 0x00, 0xb0,
	0x70, 0xa3, 0x00, 0x18, 0x70, 0xa3, 0x00, 0xc4, 0x70, 0xa3, 0x00, 0xcc, 0x70, 0xa3, 0x00, 0xd4,
	0x70, 0xa3, 0x00, 0xdc, 0x70, 0xa3, 0x00, 0x00, 0x04, 0xb8, 0x01, 0x00, 0x34, 0xb8, 0x01, 0x0c,
	0x34, 0xb8, 0x01, 0x00, 0x54, 0xb8, 0x01, 0x0c, 0x54, 0xb8, 0x01, 0x00, 0x64, 0xb8, 0x01, 0x00,
	0x84, 0xb8, 0x01, 0x00, 0xb4, 0xb8, 0x01, 0x0c, 0xb4, 0xb8, 0x01, 0x04, 0x80, 0xa3, 0x00, 0x08,
	0x80, 0xa3, 0x00, 0x0c, 0x80, 0xa3, 0x00, 0x10, 0x80, 0xa3, 0x00, 0xd0, 0x70, 0xa3, 0x00, 0x00,
};
static unsigned wifi_cfg_vendor;
static unsigned cfg_vendor_done;
static unsigned wifi_cfg_shadow;
static int cfg_shadow_done;

static const uint8_t hakios_vendor_shadow[176] = {
	0x13, 0x25, 0x00, 0x09, 0x00, 0x00, 0x3c, 0x00, 0x03, 0x00, 0x3c, 0x00,
	0x04, 0x00, 0x3c, 0x00, 0x05, 0x00, 0x3c, 0x00, 0x07, 0x00, 0x3c, 0x00,
	0x01, 0x00, 0x40, 0x00, 0x02, 0x00, 0x40, 0x00, 0x07, 0x00, 0x40, 0x00,
	0x08, 0x00, 0x40, 0x00, 0x14, 0x85, 0x00, 0x21, 0x34, 0xb0, 0xa3, 0x00,
	0x3c, 0xb0, 0xa3, 0x00, 0x44, 0xb0, 0xa3, 0x00, 0x4c, 0xb0, 0xa3, 0x00,
	0x64, 0xb0, 0xa3, 0x00, 0x28, 0xb0, 0xa3, 0x00, 0x20, 0xb0, 0xa3, 0x00,
	0x7c, 0xb0, 0xa3, 0x00, 0x00, 0x60, 0xa4, 0x00, 0x08, 0x60, 0xa4, 0x00,
	0x10, 0x60, 0xa4, 0x00, 0x18, 0x60, 0xa4, 0x00, 0x34, 0x60, 0xa4, 0x00,
	0xb0, 0x70, 0xa3, 0x00, 0x18, 0x70, 0xa3, 0x00, 0xc4, 0x70, 0xa3, 0x00,
	0xcc, 0x70, 0xa3, 0x00, 0xd4, 0x70, 0xa3, 0x00, 0xdc, 0x70, 0xa3, 0x00,
	0x00, 0x04, 0xb8, 0x01, 0x00, 0x34, 0xb8, 0x01, 0x0c, 0x34, 0xb8, 0x01,
	0x00, 0x54, 0xb8, 0x01, 0x0c, 0x54, 0xb8, 0x01, 0x00, 0x64, 0xb8, 0x01,
	0x00, 0x84, 0xb8, 0x01, 0x00, 0xb4, 0xb8, 0x01, 0x0c, 0xb4, 0xb8, 0x01,
	0x04, 0x80, 0xa3, 0x00, 0x08, 0x80, 0xa3, 0x00, 0x0c, 0x80, 0xa3, 0x00,
	0x10, 0x80, 0xa3, 0x00, 0xd0, 0x70, 0xa3, 0x00,
};

static unsigned wifi_mac = 1;  /* send the mac address request before the ini */
static unsigned wifi_msa_ready;
static unsigned wifi_msa_post;
static unsigned wifi_scan_kb = 2048;
static unsigned msa_post_done;
static unsigned last_qmi_port;  /* declare MSA ready before the mode request */
static unsigned wifi_tail;         /* hakios-tail: the vendor's three extra frames of the second boot */
static unsigned wifi_msa_first;  /* declare MSA ready before ind_register */
unsigned hakios_qmi_tail(void)
{
	return (wifi_tail);
}

static unsigned wifi_msa_info;   /* send QMI 0x2d MSA info before the mode request */
static unsigned wifi_daemon_client;
static struct hakios_qrtr_port *daemon_port;
static unsigned daemon_stage;
static uint32_t daemon_node, daemon_peer;
static uint16_t daemon_txn;
static const uint8_t topaz_cfg[571] = { 0x00,0x00,0x00,0x23,0x00,0x34,0x02,0x10,0x09,0x00,0x32,0x2e,0x30,0x2e,0x38,0x2e,0x32,0x34,0x44,0x11,0xf1,0x00,0x0c,0x00,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x40,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x04,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x00,0x00,0x08,0x00,0x00,0x00,0x05,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x00,0x04,0x00,0x00,0x40,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x06,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x40,0x00,0x00,0x00,0x00,0x00,0x00,0x07,0x00,0x00,0x00,0x04,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x09,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x0a,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x0b,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x00,0x08,0x00,0x00,0x00,0x00,0x00,0x00,0x12,0xfd,0x00,0x15,0x04,0x01,0x00,0x00,0x02,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x04,0x01,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x02,0x01,0x00,0x00,0x02,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x02,0x01,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x01,0x01,0x00,0x00,0x02,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x01,0x01,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x03,0x01,0x00,0x00,0x02,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x03,0x01,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x02,0x00,0x00,0x00,0x03,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x00,0xfe,0x00,0x00,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xfe,0x00,0x00,0x01,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x00,0x03,0x00,0x00,0x02,0x00,0x00,0x00,0x04,0x00,0x00,0x00,0x00,0x03,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0xfe,0x00,0x00,0x02,0x00,0x00,0x00,0x05,0x00,0x00,0x00,0x01,0x03,0x00,0x00,0x01,0x00,0x00,0x00,0x09,0x00,0x00,0x00,0x02,0x03,0x00,0x00,0x01,0x00,0x00,0x00,0x0a,0x00,0x00,0x00,0x00,0x06,0x00,0x00,0x01,0x00,0x00,0x00,0x0b,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x13,0x31,0x00,0x0c,0x00,0x00,0x3c,0x00,0x03,0x00,0x3c,0x00,0x04,0x00,0x3c,0x00,0x05,0x00,0x3c,0x00,0x07,0x00,0x3c,0x00,0x01,0x00,0x40,0x00,0x02,0x00,0x40,0x00,0x07,0x00,0x40,0x00,0x08,0x00,0x40,0x00,0x09,0x00,0x40,0x00,0x0a,0x00,0x40,0x00,0x0b,0x00,0x40,0x00 };
static unsigned wifi_msa_try;    /* topaz-style MSA flow: 0x2d after the host cap answers */
static unsigned msa_try_done, msa_try_sent;
static unsigned wifi_cfg_topaz, cfg_topaz_done;
static unsigned wifi_cfg_noshadow, cfg_noshadow_done;
static unsigned wifi_cfg_add13, cfg_add13_done;
static unsigned wifi_cfg_dumprd, cfg_dumprd_done;
static unsigned wifi_cal_download;   /* send QMI 0x27 cal download once a mode answer lands */
static int cal_download_done;
static unsigned wifi_cal_report;  /* ask for the cal report before the mode request */
static unsigned wifi_mode_raw;		/* send wlan mode <n> by hand (1 = FTM) */
static unsigned mode_raw_done;
static int calrep_done;
static int msa_done;
static int tail_done;
static int msa_first_done;
static int msa_info_done;
static int mac_done;
static unsigned wifi_pings;  /* empty capability requests sent before the board data */
static int pings_done;
static unsigned wifi_db127;  /* pulse the channel-127 doorbell before every channel doorbell */
static unsigned mhi_rx_slots = MHI_IPCR_RX_SLOTS;	/* wifi_rx_slots, for the ring-size question */
#define MHI_IPCR_TX 0x700000u
#define QRTR_CONTROL_PORT 0xfffffffeu
struct hakiospcie_qrtr_header { uint32_t version, type, source_node, source_port, confirm, size, dest_node, dest_port; };
struct hakiospcie_qrtr_control { uint32_t command, words[4]; };
static struct {
    unsigned command_next, command_code, tx_write, tx_read, rx_write, rx_read;
    unsigned tx_packets, tx_completed, rx_packets, hellos, services;
    uint64_t pending_command;
    uint32_t service_node, service_port, service_instance;
    bool channels, hello_sent, capability_seen, capability_ok;
    unsigned capability_count;
    uint8_t announcement[128];
    unsigned announcement_length;
    unsigned transaction, message, response_result, response_error, memory_count;
    bool response_seen, memory_ready;
    struct { uint32_t size, type, configs; uint64_t address; } memory[16];
} ipcr;
static bool ipcr_transfer_event(unsigned channel, unsigned code, uint64_t pointer, unsigned length);
static void mhi_context_address(vm_offset_t context, unsigned offset, uint64_t address) {
    wr(context + offset, address); wr(context + offset + 4, address >> 32);
}
/*
 * The radio's sleep (stock drivers/bus/mhi/core/mhi_pm.c). While doorbell 127 says 1 the radio stays in M0. Told 0, it reports M1 once
 * it has nothing to do, the host answers with M2, and with ASPM the link rests as well. Doorbells may be rung in M2; everything else
 * behind the first page of its registers needs it back in M0 (ath11k's pcic.c: wakeup and release around those accesses).
 * radio_rests is set when the driver is up; before that the radio is kept awake as it was.
 */
#define RADIO_LINGER (30 * 19200ull)      /* awake this long after the last access, in 19.2 MHz ticks */
static bool radio_rests, radio_awake = true;
static uint64_t radio_used;
static unsigned radio_sleeps, radio_wakes, radio_deaf, radio_waited;
static bool radio_in_m0(void) {
    for (unsigned i = 0; i < 2000; i++) {
        if (((rd(bar, 0x48) >> 8) & 255) == 2) { if (i > radio_waited) { radio_waited = i; } return true; }
        pause_us(10);
    }
    if (radio_deaf++ < 8) { hakiospcie_tl("wifi-pcie: the radio does not wake: MHI status %#x\n", rd(bar, 0x48)); }
    return false;
}
/* With hakiospcie_window_lock held. */
static void radio_hold(void) {
    radio_used = mach_absolute_time();
    if (!radio_rests || radio_awake) { return; }
    mhi_write_address(mhi.channel_db + 127 * 8, 1);
    radio_awake = true; radio_wakes++;
    (void)radio_in_m0();
}
static void radio_hold_for_doorbell(void) {
    lck_mtx_lock(&hakiospcie_window_lock);
    radio_hold();
    lck_mtx_unlock(&hakiospcie_window_lock);
}
/* The event "M1": it asks to sleep. Somebody may have asked for it at the same moment: then it is woken again at once. */
static void radio_wants_sleep(void) {
    if (!radio_rests) { return; }
    lck_mtx_lock(&hakiospcie_window_lock);
    wr(bar + 0x38, 4u << 8);
    radio_sleeps++;
    if (radio_awake) {
        mhi_write_address(mhi.channel_db + 127 * 8, 0);
        mhi_write_address(mhi.channel_db + 127 * 8, 1);
        (void)radio_in_m0();
    }
    lck_mtx_unlock(&hakiospcie_window_lock);
}
/* The event "M0": the event rings' doorbells once more, as mhi_pm_m0_transition() rings them. */
static void radio_woke(void) {
    if (!radio_rests) { return; }
    for (unsigned n = 0; n < 3; n++) { mhi_write_address(mhi.event_db + n * 8, WIFI_MHI_IOVA + mhi_ring_offset[n] + mhi.returned[n] * 16); }
}
/* From the worker: let it go when nobody has used it for a while. True: it is held, look again soon. */
static bool radio_let_go(void) {
    if (!radio_rests || !radio_awake) { return false; }
    lck_mtx_lock(&hakiospcie_window_lock);
    if (mach_absolute_time() - radio_used > RADIO_LINGER) {
        mhi_write_address(mhi.channel_db + 127 * 8, 0);
        radio_awake = false;
    }
    lck_mtx_unlock(&hakiospcie_window_lock);
    return radio_awake;
}
/* The link's own sleep, in the stock order (pci-msm.c msm_pcie_config_l1): the host's end, then the radio's. */
static void radio_link_rests(void) {
    wr(parf + 0x20, rd(parf, 0x20) & ~(1u << 5));            /* PARF_PM_CTRL REQ_NOT_ENTR_L1 */
    wr(dbi + 0x80, (rd(dbi, 0x80) & 0xffffu) | 2u);
    wr(config + 0x80, (rd(config, 0x80) & 0xffffu) | 2u);
    hakiospcie_tl("wifi-pcie: the link may sleep: host %#x radio %#x\n", rd(dbi, 0x80), rd(config, 0x80));
}
static void mhi_wake_pulse(void)
{
    radio_hold_for_doorbell();
    if (!wifi_db127) { return; }
    mhi_write_address(mhi.channel_db + 127 * 8, 1);
    mhi_write_address(mhi.channel_db + 127 * 8, 0);
    mhi_write_address(mhi.channel_db + 127 * 8, 1);
}


static void dump_m3(uint64_t at, unsigned size)
{
    if (!wifi_m3dump) { return; }
    vm_offset_t map = ml_io_map_unmappable(at, size, VM_WIMG_IO);
    if (!map) { hakiospcie_tl("QMI probe: the dump at %#llx cannot be mapped\n", at); return; }
    const volatile uint32_t *w = (const volatile uint32_t *)map;
    unsigned non_zero = 0, printable = 0;
    for (unsigned i = 0; i < size / 4; i++) { if (w[i]) { non_zero++; } }
    hakiospcie_tl("QMI probe: the dump at %#llx holds %u non-zero words of %u\n", at, non_zero, size / 4);
    for (unsigned i = 0; i + 4 <= size / 4; i++) {
        const volatile uint8_t *c = (const volatile uint8_t *)(w + i);
        unsigned run = 0, ok = 1;
        for (unsigned j = 0; j < 24; j++) {
            uint8_t ch = c[j];
            if (ch == 0) { break; }
            if (ch < 0x20 || ch > 0x7e) { ok = 0; break; }
            run++;
        }
        if (ok && run >= 8) {
            hakiospcie_tl("QMI probe: the dump says \"%.*s\"\n", (int)run, (const char *)c);
            printable++;
            if (printable >= 24) { return; }
        }
    }
}

static bool ipcr_send_parts(const void *head, unsigned head_length, const void *body,
    unsigned body_length, unsigned length) {
    unsigned next = hakiospcie_mhi_next(ipcr.tx_write, 32);
    if (!ipcr.channels || !length || length > MHI_IPCR_MTU || length < head_length + body_length ||
        next == ipcr.tx_read) {
        hakiospcie_tl("wifi-pcie: send_parts refused: channels %d len %u mtu %u tx_write %u tx_read %u next %u extra %#llx\n",
            ipcr.channels ? 1 : 0, length, (unsigned)MHI_IPCR_MTU, ipcr.tx_write, ipcr.tx_read, next,
            (unsigned long long)mhi_extra_pa(dma_space.extra));
        return false;
    }
    unsigned index = ipcr.tx_write;
    vm_offset_t buffer = dma_space.extra + MHI_IPCR_TX + index * MHI_IPCR_MTU;
    memcpy((void *)buffer, head, head_length);
    if (body_length) { memcpy((void *)(buffer + head_length), body, body_length); }
    if (length > head_length + body_length) {
        memset((void *)(buffer + head_length + body_length), 0, length - head_length - body_length);
    }
    dma_flush(buffer, length);
    volatile struct hakiospcie_mhi_element *tre = (void *)(dma_space.control + 0x3600 + index * 16);
    tre->pointer = WIFI_MHI_IOVA + MHI_IPCR_TX + index * MHI_IPCR_MTU;
    tre->word0 = length; tre->word1 = (2u << 16) | (1u << 9);
    __asm__ volatile("dsb sy" ::: "memory");
    ipcr.tx_write = next; ipcr.tx_packets++;
    uint64_t write = WIFI_MHI_IOVA + 0x3600 + next * 16;
    mhi_context_address(dma_space.control + 20 * 44, 36, write);
    mhi_wake_pulse();
    mhi_write_address(mhi.channel_db + 20 * 8, write);
    return true;
}

static bool ipcr_send(const void *packet, unsigned length) {
    return ipcr_send_parts(packet, length, NULL, 0, length);
}
/*
 * The firmware starts its MAC only after the host has told it that the MSA is
 * ready, and the vendor sends those messages after mission mode is accepted.
 * ath11k never sends them, so do it here, once, when the mission reply lands.
 */
static bool ipcr_qrtr_send(uint32_t type, uint32_t source_port, uint32_t node, uint32_t port, const void *payload, unsigned size);

/* HAKIOS: the calibration data the firmware writes into its second DDR window.
 * The vendor keeps that window at the same address across its power cycle, so
 * its firmware finds its calibration again on the second boot. Copy it aside
 * when the firmware reports CAL DONE and put it back before the second boot. */
static vm_offset_t cal_snapshot;
static unsigned cal_snapshot_state;

static vm_offset_t
radio_pool_kva(void)
{
	unsigned i;

	for (i = 0; i < dma_space.allocation_count; i++) {
		if (radio_pool_iova && dma_space.allocations[i].iova == radio_pool_iova) {
			return dma_space.allocations[i].cached != 0 ?
			    dma_space.allocations[i].cached : dma_space.allocations[i].uncached;
		}
	}
	return 0;
}

static uint32_t
cal_window_hash(const void *base, unsigned size)
{
	const uint8_t *bytes = base;
	uint32_t hash = 2166136261u;

	for (unsigned i = 0; i < size; i++) {
		hash ^= bytes[i];
		hash *= 16777619u;
	}
	return hash;
}

static void
cal_snapshot_take(void)
{
	if (cal_snapshot_state || !wifi_cal_restore || !radio_pool_memory ||
	    radio_pool_size < (unsigned)(8388608 + 3801088)) {
		return;
	}
	if (kmem_alloc(kernel_map, &cal_snapshot, 3801088, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		hakiospcie_tl("QMI probe: the calibration window could not be copied aside\n");
		cal_snapshot_state = 2;
		return;
	}
	memcpy((void *)cal_snapshot, (void *)(radio_pool_memory + 8388608), 3801088);
	cal_snapshot_state = 1;
	hakiospcie_tl("QMI probe: the calibration window is copied aside (3801088 bytes, hash %#x)\n",
	    cal_window_hash((void *)cal_snapshot, 3801088));
}

bool
hakios_qmi_cal_restore(void)
{
	if (cal_snapshot_state != 1 || !radio_pool_memory ||
	    radio_pool_size < (unsigned)(8388608 + 3801088)) {
		return false;
	}
	memcpy((void *)(radio_pool_memory + 8388608), (void *)cal_snapshot, 3801088);
	__asm__ volatile("dsb sy" ::: "memory");
	cal_snapshot_state = 2;
	hakiospcie_tl("QMI probe: the calibration window is put back before the second firmware boot (hash %#x)\n",
	    cal_window_hash((void *)(radio_pool_memory + 8388608), 3801088));
	return true;
}

void
hakiospcie_qmi_after_response(const uint8_t *qmi, unsigned length, unsigned node, unsigned port)
{
	static const uint8_t ready[11] = { 0x00, 0x51, 0x00, 0x2e, 0x00, 0x04, 0x00,
		0x01, 0x01, 0x00, 0x01 };
	static const uint8_t info[25] = { 0x00, 0x52, 0x00, 0x2d, 0x00, 0x12, 0x00,
		0x01, 0x08, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x10, 0x04, 0x00, 0xff, 0xff, 0xff, 0x7f };

	if ((wifi_qdss & 8u) && length >= 7 && qmi[0] == 2 && qmi[3] == 0x22) {
		qmi_athdiag_read(node, port, 0, 3, 1024);
	}

	if ((wifi_qdss & 4u) && !qdss_asked && length >= 7 && qmi[0] == 2 && qmi[3] == 0x22) {
		hakiospcie_tl("QMI probe: the mode request is answered, so QDSS is armed now\n");
		qmi_qdss_ask(node, port);
	}

	if ((wifi_qdss & 2u) && !qdss_asked && length >= 7) {
		hakiospcie_tl("QMI probe: an answer came from node %u port %u, so QDSS is armed there\n",
		    node, port);
		qmi_qdss_ask(node, port);
	}

	if (length >= 7 && qmi[0] == 4 && qmi[3] == 0x21) {
		qmi_fw_ready_frames++;
		hakiospcie_tl("QMI probe: the firmware is ready (%u so far)\n",
		    qmi_fw_ready_frames);
	}

	if (length >= 7 && qmi[0] == 4 && qmi[3] == 0x3e) {
		cal_snapshot_take();
		qmi_cal_done_frames++;
		hakiospcie_tl("QMI probe: the firmware reports CAL DONE (%u so far)\n",
		    qmi_cal_done_frames);
	}

	if (wifi_mac_cal && !mac_cal_done && length >= 7 && qmi[0] == 2 &&
	    qmi[3] == 0x22 && port != 0) {
		static const uint8_t mac[16] = { 0x00, 0x40, 0x00, 0x33, 0x00, 0x09, 0x00,
			0x10, 0x06, 0x00, 0x8c, 0xaa, 0xce, 0xb0, 0x93, 0x1c };
		mac_cal_done = 1;
		hakios_qmi_step(32, 1);
		if (ipcr.channels &&
		    ipcr_qrtr_send(1, last_qmi_port ? last_qmi_port : 0x4000, node, port,
			mac, sizeof(mac))) {
			hakiospcie_tl("QMI probe: the mac address request went out right after the calibration answer\n");
		} else {
			hakiospcie_tl("QMI probe: the mac address request did not leave\n");
		}
	}
	if (wifi_msa_try && length >= 7 && qmi[0] == 2 && qmi[3] == 0x34 && !msa_try_done) {
		static const uint8_t msa_info[25] = {
			0x00, 0x19, 0x00, 0x2d, 0x00, 0x12, 0x00,
			0x01, 0x08, 0x00, 0x00, 0x00, 0x71, 0x8e, 0x00, 0x00, 0x00, 0x00,
			0x02, 0x04, 0x00, 0x00, 0x00, 0x10, 0x00 };
		msa_try_done = 1;
		hakios_qmi_step(20, 1);
		if (ipcr.channels && port != 0 &&
		    ipcr_qrtr_send(1, last_qmi_port ? last_qmi_port : 0x4000, node, port,
			msa_info, sizeof(msa_info))) {
			hakiospcie_tl("QMI probe: the MSA info request (0x2d, addr %#x size %#x) went out\n",
			    0x8e710000u, 0x100000u);
		}
	}
	if (wifi_msa_try && length >= 7 && qmi[0] == 2 && qmi[3] == 0x2d) {
		unsigned at;
		hakiospcie_tl("QMI probe: MSA info answered: result %u error %u in %u bytes\n",
		    length > 10 ? qmi[10] : 0xffu, length > 12 ? qmi[12] : 0xffu, length);
		hakios_qmi_step(21,
		    (length > 12 ? (int)qmi[12] : 0xff) * 10 + (length > 10 ? (int)qmi[10] : 0xff));
		for (at = 0; at + 16 <= length && at < 48; at += 16) {
			hakiospcie_tl("QMI probe:   %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    qmi[at], qmi[at + 1], qmi[at + 2], qmi[at + 3],
			    qmi[at + 4], qmi[at + 5], qmi[at + 6], qmi[at + 7],
			    qmi[at + 8], qmi[at + 9], qmi[at + 10], qmi[at + 11],
			    qmi[at + 12], qmi[at + 13], qmi[at + 14], qmi[at + 15]);
		}
		if (!msa_try_sent && length > 10 && qmi[10] == 0 && ipcr.channels && port != 0) {
			msa_try_sent = 1;
			hakios_qmi_step(22, 1);
			if (ipcr_qrtr_send(1, last_qmi_port ? last_qmi_port : 0x4000, node, port,
			    ready, sizeof(ready))) {
				hakiospcie_tl("QMI probe: the MSA ready request (0x2e) went out\n");
			}
		}
	}
	if (wifi_msa_try && length >= 7 && (qmi[0] == 2 || qmi[0] == 4) &&
	    (qmi[3] == 0x2e || qmi[3] == 0x2b)) {
		hakios_qmi_step(qmi[3] == 0x2e ? 23 : 19,
		    (qmi[0] == 2 && length > 12 ? (int)qmi[12] : 0) * 100 +
		    (qmi[0] == 2 && length > 10 ? (int)qmi[10] : 200) * 10 + (qmi[0] == 4 ? 1 : 0));
		hakiospcie_tl("QMI probe: MSA %s type %u result %u error %u\n",
		    qmi[3] == 0x2e ? "ready answer" : "READY indication", qmi[0],
		    length > 10 ? qmi[10] : 0xffu, length > 12 ? qmi[12] : 0xffu);
	}
	if (wifi_cal_download) {
		hakiospcie_tl("QMI probe: cal triage len %u type %u id %#x port %#x node %#x done %d\n",
		    length, length > 0 ? qmi[0] : 0u,
		    length >= 5 ? (unsigned)(qmi[3] | (qmi[4] << 8)) : 0u,
		    port, node, cal_download_done);
	}
	if (wifi_cal_download && !cal_download_done && length >= 7 && qmi[0] == 2 && qmi[3] == 0x22) {
		/* the IDL's own TLV ids: 01 valid, 10 file_id, 11 total_size,
		 * 12 seg_id, 13 data (u16 count + bytes), 14 end */
		static const uint8_t cal[41] = {
			0x00, 0x01, 0x00, 0x27, 0x00, 0x22, 0x00,
			0x01, 0x01, 0x00, 0x01,
			0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x11, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x12, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x13, 0x02, 0x00, 0x00, 0x00,
			0x14, 0x01, 0x00, 0x01 };
		if (ipcr.channels && port && ipcr_qrtr_send(1, last_qmi_port ? last_qmi_port : 0x4000,
		    node, port, cal, sizeof(cal))) {
			cal_download_done = 1;
			hakiospcie_tl("QMI probe: the calibration download (%u bytes) went out after the mode answer\n",
			    (unsigned)sizeof(cal));
		}
	}
	if (!wifi_msa_post || msa_post_done) { return; }
	if (length < 7 || qmi[0] != 2 || qmi[3] != 0x22) { return; }
	msa_post_done = 1;
	if (!ipcr.channels || !port) { return; }
	if (!ipcr_qrtr_send(1, last_qmi_port ? last_qmi_port : 0x4000, node, port,
	    ready, sizeof(ready))) {
		hakiospcie_tl("QMI probe: the MSA ready after the mission answer did not leave\n");
		return;
	}
	hakiospcie_tl("QMI probe: the MSA ready went out after the mission answer\n");
	delay(20000);
	if (ipcr_qrtr_send(1, last_qmi_port ? last_qmi_port : 0x4000, node, port,
	    info, sizeof(info))) {
		hakiospcie_tl("QMI probe: the MSA info went out after the mission answer\n");
	}
}
static bool ipcr_qrtr_send(uint32_t type, uint32_t source_port, uint32_t node, uint32_t port,
    const void *payload, unsigned size) {
    struct hakiospcie_qrtr_header header = {1, type, 1, source_port, 0, size, node, port};
    unsigned length = sizeof(header) + ((size + 3) & ~3u);
    if (!size || length > MHI_IPCR_MTU) { return false; }
    /* the firmware download sends thousands of bytes at once: no stack copy, no 256 byte cap */
    return ipcr_send_parts(&header, sizeof(header), payload, size, length);
}
/*
 * ath11k only tells the firmware where to put a crash dump after the memory
 * reply has been answered (ATH11K_QMI_EVENT_FW_MEM_READY), which never happens
 * here.  Say it before the reply instead, so a firmware that dies on the reply
 * still has somewhere to write its last words: QMI_WLANFW_M3_INFO_REQ_V01
 * (0x3C), TLV 1 the address (u64), TLV 2 the size (u32).
 */
/*
 * When the firmware gives up it is supposed to write its last words into the
 * area the host announced in the M3 message. That memory is the radio pool, so
 * read it back and print the printable runs: the image itself holds few strings,
 * a crash record stands out.
 */
/*
 * The firmware's crash record: after it gives up (EE 3) the BHI block still
 * accepts an image request, and what it writes into that buffer is the RAM dump
 * that holds the assert text. Try it, then print what came back as text.
 */
static void
scan_buffer_text(const uint8_t *base, unsigned limit, const char *what)
{
	unsigned printed = 0;

	for (unsigned i = 0; i + 8 < limit && printed < 60; ) {
		unsigned n = 0;
		while (i + n < limit && n < 96) {
			uint8_t c = base[i + n];
			if (c < 0x20 || c > 0x7e) { break; }
			n++;
		}
		if (n >= 8) {
			char line[97];
			memcpy(line, base + i, n); line[n] = 0;
			hakiospcie_tl("QMI probe: %s text %#x: %s\n", what, i, line);
			printed++;
			i += n;
		} else {
			i++;
		}
	}
	hakiospcie_tl("QMI probe: %s: %u lines of text\n", what, printed);
}

static void
dump_buffer_words(const uint8_t *base, unsigned offset, unsigned words, const char *what)
{
	const uint32_t *w = (const uint32_t *)base;
	for (unsigned row = 0; row < words; row += 8) {
		hakiospcie_tl("QMI probe: %s %#x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			what, offset + row * 4,
			w[(offset >> 2) + row], w[(offset >> 2) + row + 1],
			w[(offset >> 2) + row + 2], w[(offset >> 2) + row + 3],
			w[(offset >> 2) + row + 4], w[(offset >> 2) + row + 5],
			w[(offset >> 2) + row + 6], w[(offset >> 2) + row + 7]);
	}
}

static void
dump_buffer_compact(const uint8_t *base, unsigned offset, unsigned words, const char *what)
{
	const uint32_t *w = (const uint32_t *)base;
	for (unsigned row = 0; row < words; row += 16) {
		hakiospcie_tl("QMI probe: %s %#x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
			what, offset + row * 4,
			w[(offset >> 2) + row], w[(offset >> 2) + row + 1],
			w[(offset >> 2) + row + 2], w[(offset >> 2) + row + 3],
			w[(offset >> 2) + row + 4], w[(offset >> 2) + row + 5],
			w[(offset >> 2) + row + 6], w[(offset >> 2) + row + 7],
			w[(offset >> 2) + row + 8], w[(offset >> 2) + row + 9],
			w[(offset >> 2) + row + 10], w[(offset >> 2) + row + 11],
			w[(offset >> 2) + row + 12], w[(offset >> 2) + row + 13],
			w[(offset >> 2) + row + 14], w[(offset >> 2) + row + 15]);
	}
}

static void
scan_rddm_keywords(const uint8_t *base, unsigned limit, unsigned vector)
{
	static const char *const runtime_needles[] = {
		"Thread create", "Err:", "wdog or kernel", "mission mode"
	};
	static const char *const fault_needles[] = { "wdog or kernel" };
	const char *const *needles;
	unsigned needle_count;

	if (vector == 0) {
		needles = runtime_needles;
		needle_count = sizeof(runtime_needles) / sizeof(runtime_needles[0]);
	} else if (vector + 1 == WIFI_RDDM_VECTORS) {
		needles = fault_needles;
		needle_count = sizeof(fault_needles) / sizeof(fault_needles[0]);
	} else {
		return;
	}
	for (unsigned n = 0; n < needle_count; n++) {
		unsigned length = 0, found = 0;
		const char *needle = needles[n];
		while (needle[length]) { length++; }
		for (unsigned i = 0; i + length <= limit && found < 6; i++) {
			if (memcmp(base + i, needle, length)) { continue; }
			unsigned start = (i > 0x60 ? i - 0x60 : 0) & ~31u;
			unsigned end = (i + length + 0x80 + 31) & ~31u;
			if (end > limit) { end = limit; }
			unsigned words = (end - start) >> 2;
			hakiospcie_tl("QMI probe: RDDM vector %u keyword '%s' at %#x\n", vector, needle, i);
			dump_buffer_words(base, start, words, "RDDM context");
			found++;
			i += length;
		}
	}
	if (vector + 1 == WIFI_RDDM_VECTORS) {
		unsigned printed = 0;
		for (unsigned i = 0; i + 4 <= limit && printed < 128; i += 4) {
			uint32_t value = *(const uint32_t *)(base + i);
			if (value >= 0x1400000u && value < 0x1900000u) {
				hakiospcie_tl("QMI probe: RDDM vector %u code-word %#x: %#x\n", vector, i, value);
				printed++;
			}
		}
	}
}

int
hakiospcie_wifi_rddm_dump(void)
{
	unsigned want = 2u << 20;

	if (!wifi_rddm || !dma_space.owned || !bar) { return -1; }
	if ((rd(bar, 0x128) & 0x3fu) != 3u) {
		hakiospcie_tl("QMI probe: no dump: the execution environment is %#x, not the error state\n", rd(bar, 0x128));
		return -2;
	}
	if (rddm_vec_ready) {
		unsigned total = 0, nonzero_total = 0;
		hakiospcie_tl("QMI probe: starting RDDM through the published RX vectors (BHI %#x %#x %#x)\n",
		    rd(bar, 0x12c), rd(bar, 0x100), rd(bar, 0x118));
		wr(bar + 0x12c, 0);
		wr(bar + 0x100, rd(bar, 0x100) | 2u);
		wr(bar + 0x118, 1);
		for (unsigned i = 0; i < 300; i++) {
			if (!(rd(bar, 0x100) & 2u)) { break; }
			pause_us(10000);
		}
		hakiospcie_tl("QMI probe: RDDM vector request returned: BHI %#x %#x %#x EE %#x\n",
		    rd(bar, 0x12c), rd(bar, 0x100), rd(bar, 0x118), rd(bar, 0x128));
		for (unsigned i = 0; i < rddm_vec_count; i++) {
			unsigned size = i + 1 == WIFI_RDDM_VECTORS ? WIFI_RDDM_LAST_SIZE :
				WIFI_RDDM_SEGMENT_SIZE;
			const uint32_t *w = (const uint32_t *)rddm_vec_memory[i];
			unsigned nonzero = 0;
			dma_flush(rddm_vec_memory[i], size);
			for (unsigned word = 0; word < size / 4; word++) {
				if (w[word]) { nonzero++; }
			}
			total += size; nonzero_total += nonzero;
			hakiospcie_tl("QMI probe: RDDM vector %u at %#llx size %#x: head %08x %08x %08x %08x %08x %08x %08x %08x\n",
				i, (unsigned long long)rddm_vec_iova[i], size,
				w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
			hakiospcie_tl("QMI probe: RDDM vector %u: tail %08x %08x %08x %08x, nonzero %u/%u, hash %#x\n",
				i, w[(size >> 2) - 1], w[(size >> 2) - 2], w[(size >> 2) - 3],
				w[(size >> 2) - 4], nonzero, size / 4,
				cal_window_hash((const void *)rddm_vec_memory[i], size));
			if (i == 0 || i + 1 == WIFI_RDDM_VECTORS) {
				dump_buffer_words((const uint8_t *)rddm_vec_memory[i], 0, 32, "RDDM head");
				if (i == 0) {
					dump_buffer_words((const uint8_t *)rddm_vec_memory[i], 0, 128, "RDDM metadata");
				}
				if (!wifi_rddm_etb) {
					scan_buffer_text((const uint8_t *)rddm_vec_memory[i], size, "RDDM vector");
					scan_rddm_keywords((const uint8_t *)rddm_vec_memory[i], size, i);
				}
			}
			if (i == 0) {
				dump_buffer_words((const uint8_t *)rddm_vec_memory[i], 0x1b000, 256, "RDDM assert log");
			}
			if (i == 6) {
				dump_buffer_words((const uint8_t *)rddm_vec_memory[i], 0x16a00, 256, "RDDM assert stack");
			}
			if (i == 5) {
				dump_buffer_words((const uint8_t *)rddm_vec_memory[i], 0x48000, 384, "RDDM memory map");
			}
			if (i == 7 && wifi_rddm_etb) {
				hakiospcie_tl("QMI probe: RDDM ETB_WCSS valid dump begins at vector offset %#x length %#x\n", 0x41c0, 0x1c00);
				dump_buffer_compact((const uint8_t *)rddm_vec_memory[i], 0x41c0, 0x1c00 / 4, "RDDM ETB");
				hakiospcie_tl("QMI probe: RDDM ETB_WCSS valid dump complete\n");
			}
		}
		hakiospcie_tl("QMI probe: RDDM RX capture: %u bytes, %u nonzero words\n", total, nonzero_total);
		return 0;
	}
	if (!rddm_memory && !dma_allocate(want, true, &rddm_memory, &rddm_iova)) {
		hakiospcie_tl("QMI probe: no memory for the crash record\n");
		return -3;
	}
	rddm_size = want;
	memset((void *)rddm_memory, 0, want);
	dma_flush(rddm_memory, want);
	hakiospcie_tl("QMI probe: asking for the crash record at %#llx, %u bytes (BHI %#x %#x %#x)\n",
	    rddm_iova, want, rd(bar, 0x12c), rd(bar, 0x100), rd(bar, 0x118));
	wr(bar + 0x12c, 0);
	wr(bar + 0x10c, rddm_iova >> 32);
	wr(bar + 0x108, rddm_iova);
	wr(bar + 0x110, want);
	/* BHICR bit 1 is the RDDM session bit in the MHI boot interface. */
	wr(bar + 0x100, rd(bar, 0x100) | 2u);
	wr(bar + 0x118, 1);
	for (unsigned i = 0; i < 300; i++) {
		if (!(rd(bar, 0x100) & 2u)) { break; }
		pause_us(10000);
	}
	hakiospcie_tl("QMI probe: after the request: BHI %#x %#x %#x EE %#x\n",
	    rd(bar, 0x12c), rd(bar, 0x100), rd(bar, 0x118), rd(bar, 0x128));
	{
		const uint32_t *w = (const uint32_t *)rddm_memory;
		hakiospcie_tl("QMI probe: crash record head: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
		hakiospcie_tl("QMI probe: crash record tail: %08x %08x %08x %08x\n",
		    w[(want >> 2) - 1], w[(want >> 2) - 2], w[(want >> 2) - 3], w[(want >> 2) - 4]);
	}
	scan_buffer_text((const uint8_t *)rddm_memory, want, "crash record");
	return 0;
}
static void
scan_pool_text(const char *why)
{
	const uint8_t *base = (const uint8_t *)radio_pool_memory;
	unsigned limit = wifi_scan_kb << 10, printed = 0;

	if (!base || !radio_pool_size) { return; }
	if (limit > radio_pool_size) { limit = radio_pool_size; }
	hakiospcie_tl("QMI probe: reading the radio's first %u KB after %s\n", limit >> 10, why);
	for (unsigned i = 0; i + 4 < limit && printed < 40; ) {
		unsigned n = 0;
		while (i + n < limit && n < 96) {
			uint8_t c = base[i + n];
			if (c < 0x20 || c > 0x7e) { break; }
			n++;
		}
		if (n >= 8) {
			char line[97];
			memcpy(line, base + i, n); line[n] = 0;
			hakiospcie_tl("QMI probe: radio text %#x: %s\n", i, line);
			printed++;
			i += n;
		} else {
			i++;
		}
	}
	hakiospcie_tl("QMI probe: %u lines of text in that window\n", printed);
}
static vm_offset_t wifi_m3_memory;
static uint64_t wifi_m3_address;
static unsigned wifi_m3_size;
static unsigned wifi_m3_transaction;
static void wifi_m3_tell(void) {
    uint8_t request[7 + 18] = {0};
    unsigned transaction;

    if (!wifi_m3 || wifi_m3_address) { return; }
    if (!dma_allocate(wifi_m3 << 10, true, &wifi_m3_memory, &wifi_m3_address)) {
        hakiospcie_tl("QMI probe: no dump area for the radio (%u KB)\n", wifi_m3);
        return;
    }
    wifi_m3_size = wifi_m3 << 10;
    transaction = ++wifi_m3_transaction + 0x800;
    request[1] = transaction; request[2] = transaction >> 8;
    request[3] = 0x3c; request[4] = 0;
    request[5] = 18; request[6] = 0;
    request[7] = 1; request[8] = 8; request[9] = 0;
    memcpy(request + 10, &wifi_m3_address, 8);
    request[18] = 2; request[19] = 4; request[20] = 0;
    memcpy(request + 21, &wifi_m3_size, 4);
    if (!ipcr_qrtr_send(1, 0x4000, ipcr.service_node, ipcr.service_port, request, sizeof(request))) {
        hakiospcie_tl("QMI probe: the dump area could not be announced\n");
        return;
    }
    hakiospcie_tl("QMI probe: told the radio its dump area is %#llx, %u bytes\n",
        wifi_m3_address, wifi_m3_size);
}
/*
 * The memory request has to be understood here, not further down: once ath11k is running
 * every packet goes straight to driver_receive() and never reaches the TLV walk in
 * ipcr_receive(), so ipcr.memory[] stayed empty and the reply was built from ath11k's
 * one-byte-off decode of the request.
 */
void
hakiospcie_note_memory_request(const uint8_t *data, unsigned size)
{
    unsigned at = 0, found = 0;

    if (ipcr.memory_count || size < 22) { return; }

    /* Do not guess the QRTR framing: look for the QMI indication itself. Its size field
     * must agree with the bytes that follow, which is what makes the match safe. */
    for (unsigned i = 0; i + 7 <= size; i++) {
        if (data[i] != 4 || data[i + 3] != 0x35 || data[i + 4] != 0) { continue; }
        if ((unsigned)(data[i + 5] | (data[i + 6] << 8)) == size - i - 7) { at = i; found = 1; break; }
    }
    if (!found) {
        return;
    }

    const uint8_t *qmi = data + at;
    unsigned end_all = size - at, pos = 7;
    hakiospcie_tl("QMI probe: 0x35 found at %u, %u bytes of body\n", at, end_all - 7);
    for (unsigned o = 0; o < end_all && o < 40; o += 8) {
        hakiospcie_tl("QMI probe: 0x35 %02u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
            o, o + 0 < end_all ? qmi[o + 0] : 0, o + 1 < end_all ? qmi[o + 1] : 0,
            o + 2 < end_all ? qmi[o + 2] : 0, o + 3 < end_all ? qmi[o + 3] : 0,
            o + 4 < end_all ? qmi[o + 4] : 0, o + 5 < end_all ? qmi[o + 5] : 0,
            o + 6 < end_all ? qmi[o + 6] : 0, o + 7 < end_all ? qmi[o + 7] : 0);
    }
    while (pos + 3 <= end_all) {
        unsigned type = qmi[pos], length = qmi[pos + 1] | (qmi[pos + 2] << 8); pos += 3;
        if (length > end_all - pos) { hakiospcie_tl("QMI probe: 0x35 tlv overruns\n"); return; }
        if (type == 1 && length && qmi[pos] && qmi[pos] <= 16) {
            unsigned count = qmi[pos], at2 = pos + 1, end = pos + length;
            for (unsigned i = 0; i < count; i++) {
                if (end - at2 < 9) { return; }
                memcpy(&ipcr.memory[i].size, qmi + at2, 4);
                memcpy(&ipcr.memory[i].type, qmi + at2 + 4, 4);
                unsigned configs = qmi[at2 + 8]; at2 += 9;
                if (configs > 2 || configs * 13 > end - at2) { return; }
                ipcr.memory[i].configs = configs; at2 += configs * 13;
                hakiospcie_tl("QMI probe: the radio asks for type %u, %u bytes, %u configs\n",
                    ipcr.memory[i].type, ipcr.memory[i].size, configs);
            }
            if (at2 != end) { return; }
            ipcr.memory_count = count;
            hakiospcie_tl("QMI probe: the request is understood, %u segments\n", count);
            wifi_m3_tell();
        }
        pos += length;
    }
}

/* A QRTR control packet is cmd + a union; RESUME_TX uses the 12-byte client form
 * (cmd, node, port).  The radio is node 7 port 1, so that is the square we grant. */
/* The firmware's flow-control entry is keyed on the destination square of its data
 * packets (node << 32 | port), so the RESUME_TX must echo that square back.  The packet
 * is the kernel's 20-byte qrtr_ctrl_pkt: cmd, then client.node, client.port, padding. */
static void qrtr_grant_for(const uint8_t *data, unsigned size)
{
	struct __attribute__((packed)) { uint32_t cmd; uint32_t node; uint32_t port; uint32_t pad[2]; } pkt;
	const uint32_t *words = (const uint32_t *)data;
	if (!wifi_grant || size < 32) { return; }
	pkt.cmd = 7;
	pkt.node = words[6];
	pkt.port = words[7];
	pkt.pad[0] = 0;
	pkt.pad[1] = 0;
	if (!ipcr_qrtr_send(7, QRTR_CONTROL_PORT, 7, QRTR_CONTROL_PORT, &pkt, sizeof(pkt))) {
		hakiospcie_tl("QMI probe: the resume for %u:%#x did not leave\n", pkt.node, pkt.port);
	} else if (wifi_grant > 1) {
		hakiospcie_tl("QMI probe: granted %u:%#x\n", pkt.node, pkt.port);
	}
}

