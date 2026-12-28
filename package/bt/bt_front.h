/* A Bluetooth controller of ours, and what makes it iOS's (bt_front.c) */
#ifndef ZETA_BT_FRONT_H
#define ZETA_BT_FRONT_H
#include <stdint.h>
struct board_bt_controller {
	const char *name;
	int (*send)(const uint8_t *h4, unsigned length);                /* a whole packet; 0: it went */
	int (*receive)(uint8_t *h4, unsigned room, unsigned wait_ms);   /* one packet's length; 0: none came */
	void (*kick)(void);                                             /* ends a wait in receive; NULL: it is short */
};
int board_bt_start(const struct board_bt_controller *controller);
#endif
