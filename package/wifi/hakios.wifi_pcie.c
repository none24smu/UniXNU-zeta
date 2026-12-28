/*
 * OnePlus 9 / SM8350 PCIe Wi-Fi bring-up. Android identifies Qualcomm
 * 17cb:1103 (CNSS QCA6490), revision 1, on PCIe root complex 0.
 * Register locations: the device FDT and OnePlusOSS SM8350 sources at
 * 13ca08fdf0979fdd61d5e8991661874bb2d19150: gcc-lahaina.c, lahaina-pcie.dtsi,
 * pci-msm.c. No network identity, calibration or credentials belong here.
 * Stages 2..15 keep endpoint DMA off; 16 verifies an unmapped DMA guard;
 * 17 transfers the original BHI prefix; 18 adds MSI/MHI events; 19 loads the
 * complete image; 20/21 test IPCR/QRTR and QMI, without RF or networking.
 * hakiospcie_wifi=1 only reads; it never starts the redwood AHB/WPSS path.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/hakios.input.h>
#include <sys/errno.h>
#include <sys/hakios.wifi_pcie.h>
#include <sys/hakios.radio_pcie.h>
#include <sys/hakios.lx.h>
#include <sys/hakios.sta.h>
#include <sys/hakios.qrtr.h>
#include <sys/systm.h>
#include <sys/random.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>   /* xnu-12377: kmem_alloc and KMA_* (mip patched vm_kern.h to include it) */
#include "hakiospcie_mhi_protocol.h"

extern int hakios_log(const char *format, ...) __printflike(1, 2);
#undef printf
#define printf hakios_log

/* ---- what this file uses before it defines it (see the end of the file) ---- */
bool hakios_qrtr_attach(int (*send)(const void *, unsigned));
void hakios_qrtr_deliver(const void *packet, unsigned length);
void hakios_qrtr_poll(void);
void hakios_qrtr_detach(void);
static int (*qrtr_send_saved)(const void *, unsigned);
static bool qrtr_keep_ports;
extern void hakios_qmi_adopt_peer(uint32_t node, uint32_t port);
int  hakiospcie_lx_os_thread(const char *name, void (*function)(void *), void *argument);

void hakiospcie_lx_os_wakeup(const void *address);
void hakiospcie_lx_os_unlock(void);


extern void hakiospcie_tl(const char *format, ...) __printflike(1, 2);
extern unsigned long gPhysBase;
extern bool hakios_wlan_service_present(void);
extern unsigned hakios_apple80211_requests(void);
static vm_offset_t gcc, pins, parf, dbi, phy, config, bar;
static bool phy_started, perst_saved, radio_started, link_started, bar_saved;
static unsigned iatu_count;
static uint32_t perst_cfg, perst_io;
static uint32_t radio_cfg, radio_io, clkreq_cfg, clkreq_io, iatu_values[2][7];
static uint32_t bar0_old, bar1_old, endpoint_command_old;
static bool sid_saved, bus_master_was_enabled, msi_saved;
static unsigned msi_offset, msi_data_offset, msi_mask_offset;
static uint32_t msi_old_control, msi_old_low, msi_old_high, msi_old_data, msi_old_mask;
static uint32_t sid_table_old[256], sid_cfg_old;
extern uint64_t kvtophys(vm_offset_t va);
/* These late BSD-init mappings must use kernel_map. The permanent io_submap
 * is only 8 MiB, and concurrent display/GPU/touch leave too little room for
 * WLAN's BAR and SMMU. Register mappings retain the existing kernel lifetime:
 * stop restores/quiesces hardware while they are valid, and this RAM kernel
 * is then discarded. DMA data aliases below still have explicit teardown. */
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern lck_mtx_t hakios_smmu_lock;
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern uint64_t gic_v3_spi_count(uint32_t intid);
static void dma_restore(void);
static bool rddm_vec_prepare(void);
static void driver_quiesce(void);
static bool driver_receive(const uint8_t *, unsigned);
static void qrtr_grant(uint32_t node, uint32_t to_port, uint32_t from_port);
static unsigned driver_in_seq, driver_out_seq;
static LCK_GRP_DECLARE(hakiospcie_wifi_group, "lemonade-wifi");
static LCK_MTX_DECLARE(hakiospcie_mhi_lock, &hakiospcie_wifi_group);
static LCK_MTX_DECLARE(hakiospcie_window_lock, &hakiospcie_wifi_group);
static unsigned wifi_mode;
/* wifi_mem_empty: answer a memory request with an empty reply */
static unsigned wifi_mem_empty;
/* HAKIOS: put segment 0/1 at this address when non-zero. */
static unsigned wifi_seg0;
static unsigned wifi_seg1;
/* HAKIOS: microseconds to hold the memory reply before it leaves. */
static unsigned wifi_mem_wait;
/* HAKIOS: the radio stops answering after ten messages. QRTR hands out credit with
 * a resume packet; try granting a credit for every frame it sends us. */
static unsigned wifi_qrtr_resume;
/* HAKIOS: qrtr credit. The radio sends ten frames and then waits, which is
 * what qrtr does when its per-port window is full: it wants RESUME_TX. */
static unsigned wifi_grant;  /* send a proper RESUME_TX for the radio after every frame */
static unsigned wifi_credit;
/* HAKIOS: host_cap feature list (TLV 0x27). 0xffffffff leaves the TLV out. */
static unsigned wifi_feature_list = 2;
static unsigned wifi_mode_nowait;
static unsigned wifi_cal_first;
static unsigned wifi_cal_file;
static unsigned wifi_cal_delay;
static unsigned wifi_rereg_delay;
static unsigned wifi_full_restart;
static unsigned restart_keep;
static unsigned wifi_boot2_wait;
static unsigned wifi_boot2_bare;
static unsigned wifi_vendor_windows;
static unsigned wifi_cal_restore;
static unsigned wifi_off_before;
static unsigned wifi_mission_retry;
static unsigned wifi_boot2_cal;
static unsigned wifi_relaunch;
static unsigned wifi_keep_pool;
static unsigned wifi_rail_cycle;  /* drop the WLAN rails for a real power cycle */   /* MHICTRL 0x402 relaunch instead of PERST */
static unsigned wifi_pool_zero;  /* zero the firmware DDR windows before the second boot */
static unsigned wifi_mission_reinit;
static unsigned wifi_vendor_seq;
static unsigned wifi_vayu_seq;  /* hakios-vayu-seq: 1 their connect order, 2 their WMI_INIT body */
static unsigned wifi_vendor_init;  /* send the vendor's own WMI_INIT body */
static unsigned wifi_init_cmdid;   /* 0: ATH11K's own id, else this one */
static unsigned wifi_mode_after;
static unsigned wifi_wmi_init_first;
static unsigned wifi_wmi_nowait;
static unsigned wifi_relink;	/* allow the PCIe root to be re-initialised */
static unsigned wifi_forced_relink;	/* let the re-download raise PERST */
static unsigned wifi_m3_at;
static unsigned wifi_ceq40;
static unsigned wifi_mac_cal;
static uint8_t hakios_rm_frame[64];
static unsigned hakios_rm_len;
static unsigned mac_cal_done;
static int vs4[5] = { -999, -999, -999, -999, -999 };


/* The implementation is split across the .inc parts below, included in order as one translation
 * unit so the driver keeps its single set of static hardware state. */
#include "hakios.wifi_pcie_setup.inc"
#include "hakios.wifi_pcie_dma.inc"
#include "hakios.wifi_pcie_mhi.inc"
#include "hakios.wifi_pcie_ipcr.inc"
#include "hakios.wifi_pcie_driver.inc"
#include "hakios.wifi_pcie_power.inc"
#include "hakios.wifi_pcie_qmi.inc"
#include "hakios.wifi_pcie_qrtr.inc"
