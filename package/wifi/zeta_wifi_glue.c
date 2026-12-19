/*
 * Surface Duo 2 (zeta) glue for the QCA6490 Wi-Fi stack of GuoTailor/mip (Mi 11 Pro "mars", SM8350,
 * xnu-12377.121.6 / iOS 26: patches/ci-wifi.patch, device-verified WPA2 + DHCP + Safari). The stack's own
 * files are unmodified apart from the ZETA_WIFI platform gates; this file supplies what mip's star kernel
 * gave them under other names (bsd/dev/star/hakios.wifi_glue.c, annibale_image.c, annibale_input.c,
 * osfmk/arm64/gic_v3_irq.c, loader_return.c), re-wired to this kernel:
 *
 *   hakios_image_file / annibale_image_file   firmware from /private/var/ngpu/firmware/<name> (amss.bin, m3.bin,
 *                                              bdwlan.elf, regdb.bin, board-2.bin; the Duo's own from
 *                                              SD2Firmware modem_a), read whole once and kept
 *   hakios_log / loader_log_line / annibale_tl the USB log (printf)
 *   gic_v3_spi_*                               UniXNU ArmCpu's armcpu_spi_attach (GICv3 at 0x17a00000);
 *                                              mip's radio path polls MHI, so nothing attaches today
 *   hakios_smmu_lock, lx_* / virtio weak stubs  as mip's glue
 *
 * Start: zeta_wifi_start() (ZetaHardware.c) after the Data volume is up, with mip's boot-args
 * hakiospcie_wifi=24 hakiospcie_runtime=1 hakiospcie_dma_verified=1 wifi_board_cap=0 wifi_mem_real=1
 * wifi_board_elf=1 wifi_grant=1.
 */
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>   /* vnode_size, as kern_exec.c includes it */
#include <sys/sysctl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#define ZETA_WIFI_FW_DIR "/private/var/ngpu/firmware/"
#define ZETA_WIFI_FILES  16
#define ZETA_WIFI_FILE_MAX (16u << 20)

/* ---- log ---- */
int
hakios_log(const char *format, ...)
{
	char line[480];
	va_list list;
	int n;

	va_start(list, format);
	n = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (n >= 0) {
		printf("%s", line);
	}
	return n;
}

void
loader_log_line(const char *line)
{
	printf("%s", line);
}

void annibale_tl(const char *format, ...) __printflike(1, 2);
void
annibale_tl(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
}

/* ---- firmware files ---- */
static struct {
	char name[48];
	uint8_t *data;
	uint64_t size;
} zeta_wifi_files[ZETA_WIFI_FILES];
static LCK_GRP_DECLARE(zeta_wifi_grp, "zeta-wifi");
static LCK_MTX_DECLARE(zeta_wifi_file_lock, &zeta_wifi_grp);

static uint8_t *
zeta_wifi_read(const char *name, uint64_t *size_out)
{
	char path[128];
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_kernel();
	off_t size = 0;
	uint8_t *data = NULL;

	if (strlen(name) + sizeof(ZETA_WIFI_FW_DIR) > sizeof(path)) {
		return NULL;
	}
	for (const char *c = name; *c; c++) {
		if (*c == '/') {
			return NULL;     /* a bare file name in the firmware directory, nothing else */
		}
	}
	snprintf(path, sizeof(path), "%s%s", ZETA_WIFI_FW_DIR, name);
	if (vnode_open(path, FREAD, 0, 0, &vp, ctx) != 0) {
		return NULL;
	}
	if (vnode_size(vp, &size, ctx) != 0 || size <= 0 || (uint64_t)size > ZETA_WIFI_FILE_MAX) {
		printf("zeta-wifi: %s: size %lld refused\n", path, (long long)size);
		goto out;
	}
	data = kalloc_data((vm_size_t)size, Z_WAITOK | Z_ZERO);
	if (data == NULL) {
		goto out;
	}
	for (off_t at = 0; at < size;) {
		const int chunk = (int)MIN(size - at, (off_t)(1u << 20));
		int resid = 0;
		if (vn_rdwr(UIO_READ, vp, (caddr_t)(data + at), chunk, at, UIO_SYSSPACE, IO_NODELOCKED,
		    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) != 0 || resid != 0) {
			kfree_data(data, (vm_size_t)size);
			data = NULL;
			goto out;
		}
		at += chunk;
	}
	*size_out = (uint64_t)size;
	printf("zeta-wifi: %s: %lld bytes\n", path, (long long)size);
out:
	vnode_close(vp, FREAD, ctx);
	return data;
}

/* mip's contract: a pointer to the whole file that stays valid; "fw" is the only directory asked for. */
const uint8_t *
annibale_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	const uint8_t *found = NULL;
	unsigned slot;

	(void)dir;
	if (disk_out != NULL) {
		*disk_out = 1;
	}
	if (name == NULL || size == NULL || strlen(name) >= sizeof(zeta_wifi_files[0].name)) {
		return NULL;
	}
	lck_mtx_lock(&zeta_wifi_file_lock);
	for (slot = 0; slot < ZETA_WIFI_FILES && zeta_wifi_files[slot].data != NULL; slot++) {
		if (strcmp(zeta_wifi_files[slot].name, name) == 0) {
			*size = zeta_wifi_files[slot].size;
			found = zeta_wifi_files[slot].data;
			break;
		}
	}
	if (found == NULL && slot < ZETA_WIFI_FILES) {
		uint64_t length = 0;
		uint8_t *data = zeta_wifi_read(name, &length);
		if (data != NULL) {
			strlcpy(zeta_wifi_files[slot].name, name, sizeof(zeta_wifi_files[slot].name));
			zeta_wifi_files[slot].size = length;
			zeta_wifi_files[slot].data = data;
			*size = length;
			found = data;
		}
	}
	lck_mtx_unlock(&zeta_wifi_file_lock);
	return found;
}

const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	return annibale_image_file(dir, name, size, disk_out);
}

/* true once the firmware the radio cannot start without is readable */
bool
zeta_wifi_firmware_present(void)
{
	uint64_t size = 0;
	return annibale_image_file("fw", "amss.bin", &size, NULL) != NULL &&
	       annibale_image_file("fw", "m3.bin", &size, NULL) != NULL;
}

/* ---- the SMMU table lock and mip's weak fallbacks ---- */
static LCK_GRP_DECLARE(hakios_smmu_group, "hakios-smmu");
LCK_MTX_DECLARE(hakios_smmu_lock, &hakios_smmu_group);

__attribute__((weak)) void hakios_virtio_net_init(void) {}
__attribute__((weak)) int lx_start(void) { return ENXIO; }
__attribute__((weak)) void lx_stop(void) {}
__attribute__((weak)) int lx_prepare(void) { return 0; }
__attribute__((weak)) int
lx_transmit(const unsigned char *frame, unsigned long length)
{
	(void)frame;
	(void)length;
	return ENXIO;
}

/* ---- GICv3 SPIs, on UniXNU ArmCpu ---- */
extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
    uint32_t *readback, uint64_t *router) __attribute__((weak_import));
extern uint64_t armcpu_spi_count(uint32_t intid) __attribute__((weak_import));
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);

#define ZETA_GICD      0x17a00000ull   /* SM8350 GIC-600 distributor (DT interrupt-controller@17a00000) */
#define ZETA_GICD_SIZE 0x10000u
#define ZETA_SPI_SLOTS 32
static volatile uint32_t *zeta_gicd;
static struct zeta_spi {
	uint32_t intid;
	void (*handler)(void *context, uint32_t intid);
	void *context;
} zeta_spi[ZETA_SPI_SLOTS];

static void
zeta_spi_trampoline(void *slot)
{
	struct zeta_spi *spi = slot;
	spi->handler(spi->context, spi->intid);
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	if (armcpu_spi_attach == NULL || handler == NULL) {
		return KERN_NOT_SUPPORTED;
	}
	if (zeta_gicd == NULL) {
		zeta_gicd = (volatile uint32_t *)ml_io_map_unmappable(ZETA_GICD, ZETA_GICD_SIZE, 0x7 /* VM_WIMG_IO */);
	}
	for (unsigned i = 0; i < ZETA_SPI_SLOTS; i++) {
		if (zeta_spi[i].handler == NULL) {
			zeta_spi[i].intid = intid;
			zeta_spi[i].context = context;
			zeta_spi[i].handler = handler;
			int r = armcpu_spi_attach(intid, edge, zeta_spi_trampoline, &zeta_spi[i], NULL, NULL);
			if (r != 0) {
				zeta_spi[i].handler = NULL;
				return r == (int)0xe00002c5 /* kIOReturnExclusiveAccess */ ? KERN_NAME_EXISTS : KERN_FAILURE;
			}
			return KERN_SUCCESS;
		}
	}
	return KERN_RESOURCE_SHORTAGE;
}

void
gic_v3_spi_mask(uint32_t intid)
{
	if (zeta_gicd != NULL && intid >= 32 && intid < 1020) {
		zeta_gicd[(0x180 + (intid / 32) * 4) / 4] = 1u << (intid % 32);   /* GICD_ICENABLER */
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

void
gic_v3_spi_unmask(uint32_t intid)
{
	if (zeta_gicd != NULL && intid >= 32 && intid < 1020) {
		zeta_gicd[(0x100 + (intid / 32) * 4) / 4] = 1u << (intid % 32);   /* GICD_ISENABLER */
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

/* ArmCpu has no detach: the line is masked and the slot's handler kept (it is never called while masked). */
void
gic_v3_spi_detach(uint32_t intid)
{
	gic_v3_spi_mask(intid);
}

uint64_t
gic_v3_spi_count(uint32_t intid)
{
	return armcpu_spi_count != NULL ? armcpu_spi_count(intid) : 0;
}

/* mip's star_platform_stubs.c: the node hakios.sta.c hangs kern.annibale.wifi_awdl_listen on */
SYSCTL_NODE(_kern, OID_AUTO, annibale, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "SM8350 sibling-port (mip) Wi-Fi controls");
