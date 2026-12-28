/*
 * zeta: ported from GuoTailor/mip (MIT / APSL 2.0) patches/ci-battery.patch bsd/dev/star/annibale_battery.c.
 * sysctl kern.zeta_battery.*; the IOPMPowerSource (ZetaBatteryIo.cpp) is made at the first report.
 *
 * The battery's numbers as the audio DSP's battery manager reports them
 * (bsd/dev/star/zeta_adsp.c), kept for sysctl diagnostics and handed on to
 * iokit/Kernel/ZetaBattery.cpp, which publishes them to Darwin as an IOPMPowerSource.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <mach/mach_types.h>
#include "ZetaBattery.h"
#include <sys/sysctl.h>
#include <sys/systm.h>

extern void IOLog(const char *format, ...) __printflike(1, 2);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern bool ZetaBatteryStart(void);                 /* iokit/Kernel/ZetaBattery.cpp */
extern void ZetaBatteryReport(const void *state, unsigned size);

/* ---- SPMI PMIC arbiter (diagnostics and, later, the charger's input current limit) ------------------- */
#define ARB_CORE_PHYS       0x0c440000UL
#define ARB_CORE_SIZE       0x1100UL
#define ARB_CHNLS_PHYS      0x0c600000UL
#define ARB_OBSRV_PHYS      0x0e600000UL
#define ARB_OBSRV_SIZE      0x100000UL
#define ARB_CNFG_PHYS       0x0c40a000UL
#define ARB_CNFG_SIZE       0x26000UL
#define ARB_APID_MAP        0x900UL               /* core: 4 bytes per APID: [23:12] PPID */
#define ARB_OWNER           0x700UL               /* cnfg: 4 bytes per APID: [2:0] owner EE */

static inline uint32_t
arb_rd(vm_offset_t at)
{
	return *(volatile uint32_t *) at;
}

static inline void
arb_wr(vm_offset_t at, uint32_t value)
{
	*(volatile uint32_t *) at = value;
}

static vm_offset_t arb_core, arb_cnfg, arb_obsrv;

static int
spmi_apid_for(uint32_t ppid, uint32_t *owner_out)
{
	vm_offset_t core, cnfg;
	uint32_t first = ~0u, first_owner = ~0u;

	if (arb_core == 0) {
		arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
		arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	}
	core = arb_core;
	cnfg = arb_cnfg;
	for (uint32_t n = 0; n < 512; n++) {
		uint32_t map = arb_rd(core + ARB_APID_MAP + 4 * n), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != ppid) {
			continue;
		}
		owner = arb_rd(cnfg + ARB_OWNER + 4 * n) & 7;
		if (owner == 0) {
			if (owner_out != NULL) {
				*owner_out = owner;
			}
			return (int)n;
		}
		if (first == ~0u) {
			first = n;
			first_owner = owner;
		}
	}
	if (first != ~0u) {
		if (owner_out != NULL) {
			*owner_out = first_owner;
		}
		return (int)first;
	}
	return -1;
}

static const char *
spmi_read_reg(uint32_t ppid, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	uint32_t owner = ~0u;
	int apid = spmi_apid_for(ppid, &owner);
	vm_offset_t at;
	uint64_t start, now, interval;
	uint32_t status, data[2];

	if (apid < 0) {
		return "no APID";
	}
	if (arb_obsrv == 0) {
		arb_obsrv = ml_io_map(ARB_OBSRV_PHYS, ARB_OBSRV_SIZE);
	}
	at = arb_obsrv + 0x80UL * (uint32_t) apid;
	nanoseconds_to_absolutetime(2000ULL * NSEC_PER_USEC, &interval);
	arb_wr(at + 0x00, (1u << 27) | ((uint32_t) reg << 4) | (count - 1));
	start = mach_absolute_time();
	do {
		status = arb_rd(at + 0x08);
		now = mach_absolute_time();
	} while (!(status & 1u) && now - start < interval);
	data[0] = arb_rd(at + 0x18);
	data[1] = count > 4 ? arb_rd(at + 0x1c) : 0;
	if (!(status & 1u)) {
		return "no answer";
	}
	if (status & 2u) {
		return "failed";
	}
	if (status & 4u) {
		return "denied";
	}
	if (status & 8u) {
		return "dropped";
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t) (data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

static void
zeta_pmic_probe(void)
{
	vm_offset_t core, cnfg;
	uint8_t b[2];
	const char *problem;

	if (arb_core == 0) {
		arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
		arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	}
	core = arb_core;
	cnfg = arb_cnfg;
	IOLog("pmic: arbiter version %#x features %#x\n", arb_rd(core), arb_rd(core + 4));
	for (uint32_t n = 0; n < 512; n++) {
		uint32_t map = arb_rd(core + ARB_APID_MAP + 4 * n);
		uint32_t ppid, owner;
		int slave;

		if (map == 0) {
			continue;
		}
		ppid = (map >> 8) & 0xfff;
		slave = (int)(ppid >> 8);
		owner = arb_rd(cnfg + ARB_OWNER + 4 * n) & 7;
		if (slave > 5) {
			continue;
		}
		problem = spmi_read_reg(ppid, 0x04, b, 2);
		if (problem != NULL) {
			IOLog("pmic: APID %u PPID %#x slave %d periph %#x owner %u: type: %s\n", n, ppid, slave, ppid & 0xff, owner,
			    problem);
		} else {
			IOLog("pmic: APID %u PPID %#x slave %d periph %#x owner %u: type %#x subtype %#x\n", n, ppid, slave, ppid & 0xff,
			    owner, b[0], b[1]);
		}
	}
}

static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_status = -1, battery_usb_type = -1;
static int battery_usb_voltage_mv = -1, battery_usb_current_ma = -1;
static int battery_charge_uah = -1, battery_full_uah = -1, battery_design_uah = -1;
static int battery_cycles = -1;
static uint64_t battery_updates;
static uint32_t battery_divisor = 1;                    /* parts of a uAh the DSP's charge counter is in */

SYSCTL_NODE(_kern, OID_AUTO, zeta_battery, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "zeta: the ADSP battery manager's readings");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current in milliamps as the DSP reports it (positive while charging)");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature in Celsius, or -273 if unknown");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if the DSP reports a battery");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if the DSP reports an attached charger");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while the DSP reports the battery charging");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_status, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_status, 0, "the DSP's battery status: 1 charging, 2 discharging, 3 not charging, 4 full");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_usb_type, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_usb_type, 0, "the adapter type the DSP reports (Linux POWER_SUPPLY_USB_TYPE_*: 1 SDP, 2 DCP, 3 CDP, 6 PD)");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_usb_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_usb_voltage_mv, 0, "USB input voltage in millivolts");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_usb_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_usb_current_ma, 0, "USB input current in milliamps");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_charge_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charge_uah, 0, "charge in the battery in uAh, or -1 if unknown");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "full charge as the gauge has learnt it, in uAh, or -1 if unknown");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "design capacity in uAh, or -1 if unknown");
SYSCTL_INT(_kern_zeta_battery, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "battery charge cycles, or -1 if unknown");
SYSCTL_UINT(_kern_zeta_battery, OID_AUTO, battery_charge_divisor, CTLFLAG_RW | CTLFLAG_LOCKED,
    &battery_divisor, 0, "parts of a uAh the DSP's charge counter is in (1 or 100)");
SYSCTL_QUAD(_kern_zeta_battery, OID_AUTO, battery_updates, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_updates, "battery readings received from the DSP");

uint32_t
zeta_battery_charge_divisor(void)
{
	return battery_divisor;
}

/* At boot: the power source exists (with empty BatteryData/ChargerData) before daemons ask for it. */
void
zeta_battery_init(void)
{
	uint32_t probe = 0;

	if (!ZetaBatteryStart()) {
		IOLog("ZetaBattery: the power source could not be made at boot\n");
	}
	if (PE_parse_boot_argn("pmic_probe", &probe, sizeof(probe)) && probe) {
		zeta_pmic_probe();
	}
}

static struct zeta_battery_pack zeta_battery_packs[ZETA_BATTERY_PACKS];
static bool zeta_battery_packs_known[ZETA_BATTERY_PACKS];
extern void ZetaBatteryPackReport(unsigned index, const void *pack, unsigned size);

bool
zeta_battery_pack_last(unsigned index, struct zeta_battery_pack *pack)
{
	if (index >= ZETA_BATTERY_PACKS || !__atomic_load_n(&zeta_battery_packs_known[index], __ATOMIC_ACQUIRE)) {
		return false;
	}
	*pack = zeta_battery_packs[index];
	return true;
}

/* From the battery manager's thread, before the report of the whole battery. */
void
zeta_battery_pack_report(unsigned index, const struct zeta_battery_pack *pack)
{
	if (index >= ZETA_BATTERY_PACKS) {
		return;
	}
	zeta_battery_packs[index] = *pack;
	__atomic_store_n(&zeta_battery_packs_known[index], true, __ATOMIC_RELEASE);
	ZetaBatteryPackReport(index, pack, sizeof(*pack));
}

static bool zeta_battery_started;

static struct zeta_battery_state zeta_battery_latest;
static bool zeta_battery_known;

/* For the SMC keys (ZetaSmc.cpp). False before the first report. */
bool
zeta_battery_last(struct zeta_battery_state *b)
{
	if (!__atomic_load_n(&zeta_battery_known, __ATOMIC_ACQUIRE)) {
		return false;
	}
	*b = zeta_battery_latest;
	return true;
}

void
zeta_battery_report(const struct zeta_battery_state *b)
{
	zeta_battery_latest = *b;
	__atomic_store_n(&zeta_battery_known, true, __ATOMIC_RELEASE);
	if (!zeta_battery_started) {
		zeta_battery_started = true;
		zeta_battery_init();
	}
	int percent = (int) (((int64_t) b->percent_hundredths + 50) / 100);
	int32_t charge = b->charge_uah;
	struct zeta_battery_state s;

	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	if (charge > 0 && battery_divisor > 1) {
		charge = (int32_t) (((int64_t) charge + battery_divisor / 2) / battery_divisor);
	}
	battery_soc_percent = percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	battery_temperature_c = (int) (((int64_t) b->temperature_hundredths + 50) / 100);
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;
	battery_status = b->status;
	battery_usb_type = b->usb_type;
	battery_usb_voltage_mv = b->usb_voltage_uv / 1000;
	battery_usb_current_ma = b->usb_current_ua / 1000;
	battery_charge_uah = charge > 0 ? charge : -1;
	battery_full_uah = b->full_uah > 0 ? b->full_uah : -1;
	battery_design_uah = b->design_uah > 0 ? b->design_uah : -1;
	battery_cycles = b->cycles > 0 ? b->cycles : -1;
	battery_updates++;
	s = *b;
	s.charge_uah = charge;
	ZetaBatteryReport(&s, sizeof(s));
}
