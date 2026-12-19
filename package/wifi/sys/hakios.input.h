/*
 * What the Wi-Fi drivers take from the rest of the kernel besides the headers they
 * already include: a file of one of the RAM disks (bsd/dev/star/annibale_image.c), and
 * the hooks of the radio (weak definitions in hakios.lx_pcie.c).
 */
#ifndef _SYS_HAKIOS_INPUT_H_
#define _SYS_HAKIOS_INPUT_H_

#include <stdbool.h>
#include <stdint.h>

/* fw/<name> is the firmware the root image put there */
const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

int hakios_wifi_say(const char *format, ...) __printflike(1, 2);
int hakios_wifi_tell(const char *format, ...) __printflike(1, 2);
uint32_t hakios_wifi_option(const char *name);
bool hakios_wifi_radio_map(uint64_t physical, uint64_t size, unsigned long long *address);
bool hakios_wifi_radio_msi(unsigned long long *address, uint32_t *data, uint32_t *first_spi);
bool hakios_wifi_radio_address(uint8_t *address);
bool hakios_wifi_network(uint8_t *name, unsigned *name_length, uint8_t *passphrase, unsigned *passphrase_length);
int hakios_lx_start(void);
void hakios_lx_stop(void);

#endif /* _SYS_HAKIOS_INPUT_H_ */
