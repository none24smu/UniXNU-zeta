/* The Bluetooth half of the iPhone Duo's radio ("Centauri Beta"), as the packet thread sees it. Packets are whole H4 packets. */
#ifndef ZETA_CENTAURI_H
#define ZETA_CENTAURI_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void     centauri_chip(void);                                      /* the chip itself; before the first program runs */
void     centauri_wlan_crashed(const char *processor, uint64_t number); /* tells wifid that the Wi-Fi firmware has died */
bool     centauri_publish(void (*wake)(void), void (*reset)(void)); /* the two services bluetoothd looks for */
bool     centauri_ready(void);                                      /* bluetoothd has its command channel open */
unsigned centauri_take(uint8_t *h4, unsigned room);                 /* the next packet bluetoothd wrote; 0: none */
bool     centauri_give(const uint8_t *h4, unsigned length);         /* one for bluetoothd; false: its ring is full */
#ifdef __cplusplus
}
#endif
#endif
