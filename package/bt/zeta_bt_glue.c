/*
 * Surface Duo 2 (zeta) glue for the QCA6490 Bluetooth driver of ouou12138/hackios-venus (Mi 11, SM8350; adapted there from
 * b1ackm4x/hackios-xnu-kernel; verified: QCA6490 identified, HCI reset, RAM patch + NVM download, passive LE scan, native
 * stack takeover on iOS 16.5). Its names, re-wired here:
 *   redwood_tl                  the USB log
 *   redwood_image_file          the Wi-Fi kit's firmware reader (/private/var/ngpu/firmware/<name>: hpbtfw10.tlv, hpnv10.bXX, bt-address)
 *   venus_lmd_radio_supply_on   the Wi-Fi kit's RPMh rail vote (hakios.radio_pcie.c), so both radios keep one vote per rail
 * Start: vbt=<mode> (3 identify, 4 + firmware, 5 + passive LE scan, 6 native stack), from ZetaHardware.c.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/systm.h>

extern const uint8_t *annibale_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern bool hakiospcie_radio_supply_on(const char *name, unsigned millivolts);

void redwood_tl(const char *format, ...) __printflike(1, 2);
void
redwood_tl(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
}

const uint8_t *
redwood_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	return annibale_image_file(dir, name, size, disk_out);
}

bool
venus_lmd_radio_supply_on(const char *name, unsigned millivolts)
{
	return hakiospcie_radio_supply_on(name, millivolts);
}
