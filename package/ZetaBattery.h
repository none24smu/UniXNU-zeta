/*
 * What the audio DSP's battery manager (PMIC_RTR_ADSP_APPS, owner 32778) says about the
 * battery and the USB port, as bsd/dev/star/zeta_adsp.c hands it to
 * bsd/dev/star/zeta_battery.c and iokit/Kernel/ZetaBattery.cpp.
 */
#ifndef ZETA_BATTERY_H
#define ZETA_BATTERY_H

#include <sys/types.h>

struct zeta_battery_state {
	uint32_t size;
	int32_t percent_hundredths;     /* hundredths of a percent: 2345 is 23.45% */
	int32_t voltage_uv;             /* battery voltage, microvolts */
	int32_t current_ua;             /* the DSP's battery current: negative while the battery takes charge */
	int32_t temperature_hundredths; /* hundredths of a degree Celsius */
	int32_t present, external, status;  /* status: 1 charging, 2 discharging, 3 not charging, 4 full */
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type;               /* Linux POWER_SUPPLY_USB_TYPE_*: 1 SDP, 2 DCP, 3 CDP, 6 PD, ... */
	int32_t usb_voltage_uv, usb_current_ua;
};

/*
 * One of the phone's two battery packs, as its own gauge has it (Microsoft's additions to the battery manager: opcodes 0x81 and 0x83,
 * and the block of 266 bytes that Android's surface_integration_telemetry_framework.so takes apart).
 */
#define ZETA_BATTERY_PACKS 2
struct zeta_battery_pack {
	uint32_t size;
	int32_t values[10];             /* current, voltage, remaining, full, percent, temperature, status, design, present, cycles */
	uint32_t good;                  /* a bit for each value that was answered */
	uint32_t block_size;
	uint8_t block[280];
};

extern void zeta_battery_pack_report(unsigned index, const struct zeta_battery_pack *pack);
extern bool zeta_battery_pack_last(unsigned index, struct zeta_battery_pack *pack);
extern void zeta_battery_init(void);
extern void zeta_battery_report(const struct zeta_battery_state *b);
extern bool zeta_battery_last(struct zeta_battery_state *b);

/* The USB-C port as its controller tells it (ZetaUcsi.inc), in UCSI's own layouts. */
struct zeta_port_state {
	uint32_t size, good, version, changes;
	uint8_t ability[16], port_ability[16], status[16], cable[16];
	uint32_t partner_source[8], partner_sink[4], own_source[4], own_sink[4];
	uint8_t pan[16];        /* [0] the port, [1] the plug's side (0, 1; 2: nothing plugged in), [2] the signals' use */
};
/* Whoever wants to know of changes at the port sets this (ZetaPort.cpp). */
extern void (*volatile zeta_port_told)(const struct zeta_port_state *port);

#endif /* ZETA_BATTERY_H */
