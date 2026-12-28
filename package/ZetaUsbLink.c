/*
 * Surface Duo 2 (zeta): keeps the USB link up when the audio DSP takes over the USB-C port.
 *
 * The DSP's charger firmware (pmic_glink's charger_pd) owns the port once it runs. For its charger detection it takes the data
 * lines from the controller (PHY CFG0 bit 0, UTMI_PHY_DATAPATH_CTRL_OVERRIDE_EN, with UTMI_CTRL0's OPMODE non-driving) and leaves
 * them so: the PC sees the phone leave the bus while iOS goes on, until the PHY is reset. The stock kernel then goes through its USB driver's role switch: VBUS valid to the controller, the HS PHY's
 * supplies and init, and the pull-up again (msm-5.4 dwc3-msm.c dwc3_otg_start_peripheral, phy-msm-snps-hs.c msm_hsphy_init).
 * This does the same for UniXNU's native-dwc3-console.c, whose buffered log goes out once the PC has the phone back:
 *
 *   1  the frame number in DSTS stands still, or the link state is not "on": the link is lost
 *   2  off the bus, the controller's soft reset and setup, and on again (unixnu_dwc3_reattach, Dwc3Reattach.inc)
 *   3  the same with the PHY's reset and stock init in between: at once when the data lines are taken, else every second try
 *
 * The PHYs' supplies are voted for from the start (zeta_usb_supplies, ZetaAdspPlatform.inc), as the stock USB driver does.
 *
 * The registers before and after each try go to the log and to /private/var/ngpu/usb-link.log, which outlives the link.
 * zeta-usb-link=0 turns it off. Shell: "usb" shows the state, "usb again" does 2, "usb phy" does 3, and "deadman <seconds>"
 * returns to the bootloader when the link is lost for that long (0 = off), so a test never needs hands on the phone.
 */
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern void IOSleep(unsigned int milliseconds);
extern uint64_t mach_absolute_time(void);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern bool zeta_usb_supplies(void) __attribute__((weak_import));
extern int zeta_spmi_get(unsigned sid, unsigned address, unsigned count, uint8_t *bytes) __attribute__((weak_import));
extern int unixnu_dwc3_reattach(void (*between)(void)) __attribute__((weak_import));
extern volatile uint32_t unixnu_dwc3_phase __attribute__((weak_import));

#define LINK_LOG        "/private/var/ngpu/usb-link.log"
#define DCTL            0x704
#define DSTS            0x70c
#define GUSB2PHYCFG     0x200
#define HS_PHY_CTRL     0x810
#define TICKS_PER_MS    19200ULL

static volatile uint32_t *link_core, *link_scratch, *link_phy, *link_reset;     /* 0xa60c000, 0xa6f8000, 0x88e3000, 0x112000 */
static uint32_t link_tuning[4];         /* the firmware's PARAMETER_OVERRIDE_X0..X3 */
static bool link_up, link_log_dirty;
static unsigned link_losses, link_tries, link_request;
static uint64_t link_deadman;           /* ms the link may be lost, 0 = off */
static char link_log[12288];
static unsigned link_log_used;

static uint64_t
link_ms(void)
{
	return mach_absolute_time() / TICKS_PER_MS;
}

static void link_say(const char *format, ...) __printflike(1, 2);
static void
link_say(const char *format, ...)
{
	char line[240];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("zeta-usb: %s\n", line);
	if (link_log_used + strlen(line) + 16 < sizeof(link_log)) {
		link_log_used += (unsigned)snprintf(link_log + link_log_used, sizeof(link_log) - link_log_used, "%8llu %s\n", link_ms(), line);
		link_log_dirty = true;
	}
}

static void
link_log_write(void)
{
	vfs_context_t context;
	vnode_t vp = NULLVP;
	int resid = 0;

	if (!link_log_dirty) {
		return;
	}
	context = vfs_context_create(NULL);
	if (vnode_open(LINK_LOG, FWRITE | O_CREAT | O_TRUNC, 0644, 0, &vp, context) == 0) {
		vn_rdwr(UIO_WRITE, vp, link_log, (int)link_log_used, 0, UIO_SYSSPACE, IO_NOAUTH | IO_SYNC,
		    vfs_context_ucred(context), &resid, vfs_context_proc(context));
		vnode_close(vp, FWRITE, context);
		link_log_dirty = false;
	}
	vfs_context_rele(context);
}

static void
link_wr(volatile uint32_t *base, unsigned offset, uint32_t value)
{
	base[offset / 4] = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* msm_usb_write_readback */
static void
link_field(unsigned offset, uint32_t mask, uint32_t value)
{
	link_wr(link_phy, offset, (link_phy[offset / 4] & ~mask) | value);
	if ((link_phy[offset / 4] & mask) != value) {
		link_say("PHY %#x does not keep %#x: %#x", offset, value, link_phy[offset / 4]);
	}
}

static void
link_show(const char *when)
{
	static const struct { char name[12]; uint8_t sid; uint16_t address; uint8_t count; } pmic[] = {
		{ "L1B", 1, 0xc108, 1 }, { "L1B on", 1, 0xc146, 1 }, { "L2B", 1, 0xc208, 1 }, { "L2B on", 1, 0xc246, 1 },
		{ "L5B", 1, 0xc508, 1 }, { "L5B on", 1, 0xc546, 1 }, { "L1C", 2, 0xc108, 1 }, { "L1C on", 2, 0xc146, 1 },
		{ "typec", 3, 0x2b04, 8 }, { "typec mode", 3, 0x2b44, 8 }, { "apsd", 3, 0x2907, 8 },
	};
	char line[200];
	int used = 0;

	link_say("%s: DCTL %08x DSTS %08x GCTL %08x PHYCFG %08x HS_PHY_CTRL %08x PWR_EVNT %08x EUD %08x", when, link_core[DCTL / 4],
	    link_core[DSTS / 4], link_core[0x110 / 4], link_core[GUSB2PHYCFG / 4], link_scratch[HS_PHY_CTRL / 4],
	    link_scratch[0x858 / 4], link_phy[-0x1000 / 4]);
	link_say("%s: PHY 3c %08x 50 %08x 54 %08x 58 %08x 5c %08x 60 %08x 64 %08x 94 %08x a0 %08x BCR %x", when, link_phy[0x3c / 4],
	    link_phy[0x50 / 4], link_phy[0x54 / 4], link_phy[0x58 / 4], link_phy[0x5c / 4], link_phy[0x60 / 4], link_phy[0x64 / 4],
	    link_phy[0x94 / 4], link_phy[0xa0 / 4], link_reset[0]);
	if (!zeta_spmi_get) {
		return;
	}
	for (unsigned i = 0; i < sizeof(pmic) / sizeof(pmic[0]); i++) {
		uint8_t bytes[8] = { 0 };
		const int error = zeta_spmi_get(pmic[i].sid, pmic[i].address, pmic[i].count, bytes);

		used += snprintf(line + used, sizeof(line) - (size_t)used, " %s", pmic[i].name);
		for (unsigned b = 0; b < pmic[i].count && !error; b++) {
			used += snprintf(line + used, sizeof(line) - (size_t)used, " %02x", bytes[b]);
		}
		used += snprintf(line + used, sizeof(line) - (size_t)used, error ? " error %d," : ",", error);
	}
	link_say("%s:%s", when, line);
}

/* The PC sends a start of frame every 125 us, and DSTS counts them (bits 3..16); the link state (bits 18..21) is 0 when on. */
static bool
link_alive(void)
{
	const uint32_t before = link_core[DSTS / 4];

	IOSleep(3);
	const uint32_t after = link_core[DSTS / 4];
	return ((after >> 18) & 15) == 0 && ((before ^ after) & 0x1fff8) != 0;
}

/* msm_hsphy_reset and msm_hsphy_init, with the tuning the firmware left */
static void
link_phy_init(void)
{
	link_wr(link_reset, 0, link_reset[0] | 1);      /* GCC_QUSB2PHY_PRIM_BCR */
	IOSleep(1);
	link_wr(link_reset, 0, link_reset[0] & ~1u);
	IOSleep(1);
	link_field(0x94, 1u << 1, 1u << 1);             /* CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN */
	link_field(0x50, 1u << 1, 1u << 1);             /* UTMI_CTRL5: POR */
	link_field(0x54, 7u << 4, 0);                   /* COMMON0: FSEL */
	link_field(0x58, 1u << 5, 1u << 5);             /* COMMON1: PLLBTUNE */
	link_field(0xa0, 3, 2);                         /* REFCLK_CTRL */
	link_field(0x58, 1u << 4, 1u << 4);             /* COMMON1: VBUSVLDEXTSEL0 */
	link_field(0x60, 1, 1);                         /* CTRL1: VBUSVLDEXT0 */
	for (unsigned i = 0; i < 4; i++) {
		link_field(0x6c + 4 * i, 0xff, link_tuning[i] & 0xff);
	}
	link_field(0x5c, 1, 1);                         /* COMMON2: VREGBYPASS */
	link_field(0x64, 3u << 2, 3u << 2);             /* CTRL2: USB2_SUSPEND_N_SEL, USB2_SUSPEND_N */
	link_field(0x3c, 1, 1);                         /* UTMI_CTRL0: SLEEPM */
	link_field(0x54, 1u << 2, 0);                   /* COMMON0: SIDDQ */
	link_field(0x50, 1u << 1, 0);                   /* UTMI_CTRL5: POR */
	link_field(0x64, 1u << 3, 0);                   /* CTRL2: USB2_SUSPEND_N_SEL */
	link_field(0x94, 1u << 1, 0);                   /* CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN */
	IOSleep(1);
}

static void
link_again(bool phy)
{
	const int result = unixnu_dwc3_reattach(phy ? link_phy_init : NULL);

	link_say("detached, controller%s reset, attached: %s (%d)", phy ? " and PHY" : "", result ? "FAILED" : "ok", result);
}

static void
link_thread(void *parameter, wait_result_t result)
{
	uint64_t lost_at = 0, next_try = 0;
	bool shown = false;

	(void)parameter;
	(void)result;
	link_say("the USB supplies are %s", zeta_usb_supplies && zeta_usb_supplies() ? "voted for" : "NOT VOTED FOR");
	for (;;) {
		const bool alive = link_alive();
		const uint64_t now = link_ms();

		if (link_request) {
			const bool phy = link_request == 2;

			link_request = 0;
			link_show("asked, before");
			link_again(phy);
		} else if (alive) {
			if (!shown) {
				link_show("first seen on");
				shown = true;
			}
			if (!link_up && lost_at) {
				link_say("THE LINK IS BACK after %llu ms and %u tries", now - lost_at, link_tries);
				link_show("back");
			}
			link_up = true;
			lost_at = 0;
			link_tries = 0;
		} else if (link_up) {
			link_up = false;
			lost_at = now;
			next_try = now + 1000;          /* a PC's own bus reset and the port's hand-over take less */
			link_losses++;
			link_say("the link is lost (loss %u)", link_losses);
			link_show("lost");
		} else if (lost_at && now >= next_try) {
			link_tries++;
			if (link_tries <= 8) {
				link_show("before a try");
			}
			link_again((link_phy[0x94 / 4] & 1) || (link_tries & 1) == 0);
			next_try = now + (link_tries < 8 ? 3000 : 15000);
		}
		link_log_write();
		if (link_deadman && !link_up && lost_at && now - lost_at > link_deadman) {
			register uint64_t x0 __asm__("x0") = 0x84000009;        /* PSCI SYSTEM_RESET, as the shell's reboot */

			link_say("deadman: %llu ms without a link: returning to the bootloader", now - lost_at);
			link_show("deadman");
			link_log_write();
			IOSleep(500);
			extern void (*zeta_before_reset)(void);
			if (zeta_before_reset) { zeta_before_reset(); }
			x0 = 0x84000009;
			__asm__ volatile ("smc #0" : "+r" (x0) :: "x1", "x2", "x3", "memory");
		}
		IOSleep(100);
	}
}

int
zeta_usb_shell(int argc, char **argv)
{
	if (!link_core) {
		printf("zeta-usb: off\n");
		return ENODEV;
	}
	if (argc >= 2 && strcmp(argv[0], "deadman") == 0) {
		unsigned seconds = 0;

		for (const char *p = argv[1]; *p >= '0' && *p <= '9'; p++) {
			seconds = seconds * 10 + (unsigned)(*p - '0');
		}
		link_deadman = seconds * 1000ULL;
		printf("zeta-usb: deadman %u s\n", seconds);
		return 0;
	}
	if (argc >= 2) {
		link_request = strcmp(argv[1], "phy") == 0 ? 2 : 1;
		return 0;
	}
	printf("zeta-usb: link %s, %u losses, deadman %llu ms\n", link_up ? "on" : "off", link_losses, link_deadman);
	link_show("now");
	return 0;
}

void
zeta_usb_link_start(void)
{
	thread_t thread;
	unsigned on = 1;

	PE_parse_boot_argn("zeta-usb-link", &on, sizeof(on));
	if (!on || !&unixnu_dwc3_phase || !unixnu_dwc3_reattach || unixnu_dwc3_phase < 4) {
		return;
	}
	link_core = (volatile uint32_t *)ml_io_map(0xa60c000, 0x1000);
	link_scratch = (volatile uint32_t *)ml_io_map(0xa6f8000, 0x1000);
	link_phy = (volatile uint32_t *)(ml_io_map(0x88e2000, 0x2000) + 0x1000);
	link_reset = (volatile uint32_t *)ml_io_map(0x112000, 0x1000);
	for (unsigned i = 0; i < 4; i++) {
		link_tuning[i] = link_phy[(0x6c + 4 * i) / 4];
	}
	if (kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
