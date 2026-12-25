/*
 * Surface Duo 2 (zeta): boot-time start of the hardware ported from the SM8350 sibling ports, each behind
 * its own boot-arg so one image can carry all of them and any one can be left off:
 *
 *   zeta-adsp=1        ADSP (TrustZone PAS, SMEM/SMP2P/GLINK) + pmic_glink battery manager (ZetaAdsp.c, from
 *                      GuoTailor/mip ci-battery.patch). Firmware: /private/var/ngpu/firmware/adsp.mdt + adsp.b00..b26.
 *   hakiospcie_wifi=24 QCA6490 Wi-Fi on PCIe0 (wifi/, from mip ci-wifi.patch; with mip's hakiospcie_runtime=1
 *                      hakiospcie_dma_verified=1 wifi_board_cap=0 wifi_mem_real=1 wifi_board_elf=1 wifi_grant=1).
 *                      Firmware: /private/var/ngpu/firmware/amss.bin, m3.bin, bdwlan.elf, regdb.bin.
 *   vbt=<3..6>         QCA6490 Bluetooth on QUP SE13 (bt/, from ouou12138/hackios-venus, re-pinned from venus's SE18): 3 identify,
 *                      4 + RAM patch/NVM, 5 + passive LE scan, 6 hand to the native stack. Firmware: /private/var/ngpu/firmware/hpbtfw10.tlv,
 *                      hpnv10.bXX, bt-address (6 bytes). 3..5 run before Wi-Fi (they refuse while WLAN_EN is up), 6 after it.
 *   offline-volume-keys=1 (HidInputProbe.cpp, started by itself with offline-power-key=1)
 *
 * zhw=<n> turns them on in one short argument (the boot-args line is limited to 1023 bytes and the running image uses 1013):
 *   bit 0 (1)  ADSP + battery, as zeta-adsp=1
 *   bit 1 (2)  Wi-Fi with mip's verified runtime profile, as hakiospcie_wifi=24 hakiospcie_runtime=1 hakiospcie_dma_verified=1
 *              wifi_board_cap=0 wifi_mem_real=1 wifi_board_elf=1 wifi_grant=1 wifi_fw=amss.bin (the Duo's image)
 *   bit 2 (4)  power key + volume keys, as offline-power-key=1 offline-volume-keys=1
 *   bits 4..6  Bluetooth mode, as vbt=<mode>
 * so zhw=87 (0x57) is everything with the Bluetooth LE scan. Any of the long arguments, when given, wins over zhw.
 *
 * wifi_early=1 (mip's knob) claims the radio's low DMA windows from zeta_hardware_start(), at IOKit start, before userland.
 * The firmware is on the Data volume, so this waits for it (at most zeta-hw-wait seconds, default 600) on its
 * own thread, started from zeta_shell_start(). Shell: "hw" reports what was started.
 */
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <stdbool.h>
#include <stdint.h>

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern kern_return_t thread_terminate(thread_t);
extern void IOSleep(unsigned int milliseconds);

extern int zeta_adsp_shell(int argc, char **argv) __attribute__((weak_import));
extern bool zeta_wifi_firmware_present(void) __attribute__((weak_import));
extern void zeta_wifi_publish_wlan_node(void) __attribute__((weak_import));
extern void hakios_net_init(void) __attribute__((weak_import));
extern void hakiospcie_wifi_init(void) __attribute__((weak_import));
extern void hakiospcie_wifi_init_early(void) __attribute__((weak_import));
extern void venus_bluetooth_init(void) __attribute__((weak_import));
extern void zeta_network_stack_start(void) __attribute__((weak_import)); // NetworkStack.cpp

static bool zeta_hw_file(const char *path);
static const char *zeta_hw_adsp = "off", *zeta_hw_wifi = "off", *zeta_hw_bt = "off";

static void
zeta_hw_bluetooth(void)
{
	if (venus_bluetooth_init == NULL) {
		zeta_hw_bt = "not built";
	} else if (!zeta_hw_file("/private/var/ngpu/firmware/hpbtfw10.tlv")) {
		zeta_hw_bt = "no /private/var/ngpu/firmware/hpbtfw10.tlv";
	} else {
		venus_bluetooth_init();     /* vbt= picks the mode; 6 runs on its own thread */
		zeta_hw_bt = "started";
	}
	printf("zeta-hw: bluetooth: %s\n", zeta_hw_bt);
}

static bool
zeta_hw_file(const char *path)
{
	vnode_t vp = NULLVP;
	if (vnode_lookup(path, 0, &vp, vfs_context_kernel()) != 0) {
		return false;
	}
	vnode_put(vp);
	return true;
}

/* zhw=<n>, see the header; read by the Wi-Fi, Bluetooth and HID units too (weakly) */
unsigned zeta_hw_flags(void);
unsigned
zeta_hw_flags(void)
{
	static unsigned flags = ~0u;
	if (flags == ~0u) {
		unsigned value = 0;
		PE_parse_boot_argn("zhw", &value, sizeof(value));
		flags = value;
	}
	return flags;
}

static void
zeta_hw_thread(void *parameter, wait_result_t result)
{
	(void)parameter;
	(void)result;
	const unsigned zhw = zeta_hw_flags();
	unsigned adsp = zhw & 1, wifi = (zhw & 2) ? 24 : 0, bt = (zhw >> 4) & 7, wait = 600;
	printf("zeta-hw: zhw=%#x\n", zhw);
	PE_parse_boot_argn("vbt", &bt, sizeof(bt));
	PE_parse_boot_argn("zeta-adsp", &adsp, sizeof(adsp));
	PE_parse_boot_argn("hakiospcie_wifi", &wifi, sizeof(wifi));
	PE_parse_boot_argn("zeta-hw-wait", &wait, sizeof(wait));

	/* the firmware lives on the Data volume (/private/var/tmp is emptied at boot, and the root
	 * filesystem has its own /private/var before Data mounts): wait for the directory itself */
	unsigned waited = 0;
	while (!zeta_hw_file("/private/var/ngpu/firmware") && waited < wait) {
		IOSleep(2000);
		waited += 2;
	}
	printf("zeta-hw: /private/var/ngpu/firmware %s after %u s\n", waited < wait ? "ready" : "still missing", waited);

	if (adsp) {
		if (zeta_adsp_shell == NULL) {
			zeta_hw_adsp = "not built";
		} else if (!zeta_hw_file("/private/var/ngpu/firmware/adsp.mdt")) {
			zeta_hw_adsp = "no /private/var/ngpu/firmware/adsp.mdt";
		} else {
			char a0[] = "adsp";
			char *argv[] = {a0, NULL};
			zeta_hw_adsp = zeta_adsp_shell(1, argv) == 0 ? "started (adsp status)" : "refused";
		}
		printf("zeta-hw: adsp: %s\n", zeta_hw_adsp);
	}
	if (bt >= 1 && bt <= 5) {
		zeta_hw_bluetooth();
	}
	if (wifi) {
		if (hakiospcie_wifi_init == NULL || hakios_net_init == NULL || zeta_wifi_firmware_present == NULL) {
			zeta_hw_wifi = "not built";
		} else if (!zeta_wifi_firmware_present()) {
			zeta_hw_wifi = "no /private/var/ngpu/firmware/amss.bin + m3.bin";
		} else {
			if (zeta_wifi_publish_wlan_node != NULL) {
				zeta_wifi_publish_wlan_node();
			}
			hakios_net_init();          /* en0, whose link is the radio */
			hakiospcie_wifi_init();     /* mip's mode/boot-arg handling from here on */
			zeta_hw_wifi = "started";
		}
		printf("zeta-hw: wifi: %s\n", zeta_hw_wifi);
	}
	if (bt == 6) {
		zeta_hw_bluetooth();
	}
	thread_terminate(current_thread());
}

void
zeta_hardware_start(void)
{
	thread_t thread;
	if (zeta_network_stack_start != NULL) {
		zeta_network_stack_start();
	}
	/* mip's bsd_init hook: with wifi_early=1 the radio's low DMA windows are claimed now, before userland fragments memory
	 * (it powers the root port and reserves; firmware comes later, from hakiospcie_wifi_init). */
	unsigned early = 0;
	if (hakiospcie_wifi_init_early != NULL && PE_parse_boot_argn("wifi_early", &early, sizeof(early)) && early) {
		hakiospcie_wifi_init_early();
	}
	if (kernel_thread_start(zeta_hw_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

int
zeta_hardware_shell(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	printf("hw: adsp %s; wifi %s; bluetooth %s\n", zeta_hw_adsp, zeta_hw_wifi, zeta_hw_bt);
	return 0;
}
