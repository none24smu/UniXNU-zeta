/*
 * Bluetooth: the thread that carries packets between iOS's bluetoothd (Centauri.cpp, the iPhone Duo's radio as that program sees
 * it) and the phone's own controller (venus_bluetooth.c).
 *
 * Whole H4 packets: what bluetoothd writes goes to the controller, or is answered here (bt_hci.h: what a controller that is not
 * Apple's does not answer as bluetoothd wants); what the controller says goes back as bluetoothd is to see it.
 *
 * From drivers/board/bt_host.c of HackiOS (hakios-xnu-kernel), after HakiOS's MediaTek port (hakios-mt6768) and the OnePlus Nord 2
 * port of iOS built on it (frxncyyy/ios-denniz, piece 0721), all Apple Public Source License 2.0, as is this file.
 *
 * bt_quirks=BITS: what is answered or changed (bt_hci.h, default BT_Q_DEFAULT). bt_trace=N: the first N packets in the log.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include "bt_front.h"
#include "bt_hci.h"
#include "centauri.h"

extern void IOSleep(unsigned);
#define say(...) printf(__VA_ARGS__)

static const struct board_bt_controller *controller;
static uint32_t quirks = BT_Q_DEFAULT;
static uint32_t adv_turn;                               /* the next channel given to an advertisement */
static uint32_t trace;          /* bt_trace=N: the first N packets each way said in the log (their heads) */
static uint32_t said;           /* (how many have been) */

static uint32_t trace_some;
/* a packet's head in the log, while bt_trace lasts: > to the controller, < from it, = answered here, ~ sent in its place */
static void
trace_packet(char way, const uint8_t *p, unsigned n)
{
	char line[3 * 24 + 1];
	unsigned at = 0;

	if (said >= trace) {
		return;
	}
	if (trace_some && n >= 4 && p[0] == BT_H4_EVENT && p[1] == 0x3e && (p[3] == 0x02 || p[3] == 0x0d)) {
		return;
	}
	said++;
	for (unsigned i = 0; i < n && i < 24; i++) {
		at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", p[i]);
	}
	say("bt: %c#%u %u bytes: %s%s\n", way, said, n, line, n > 24 ? "..." : "");
}

static uint32_t rx_dropped, tx_dropped, answered_here, sent, received;
static volatile bool reset_wanted;

static uint8_t to_controller[BT_H4_MOST], from_controller[BT_H4_MOST], answer[300], translated[300];

/* HCI commands sent in place of bluetoothd's vendor ones (bt_translate), whose answers go back under the vendor opcode */
#define PENDING 4
static struct { uint16_t sent, asked; } pending[PENDING];
static uint32_t translations;

/* the iPhone Duo's scan command carried out (bt_scan_*), and the advertisements heard */
static struct bt_scan scan;
static uint32_t reports, scans;
static struct bt_seen seen;     /* the advertisements bluetoothd was told of */

/* advertising sets' addresses given late (bt_adv_*), and the answer kept back meanwhile */
static struct bt_adv adv;
static uint8_t adv_command[16], adv_held[64];
static unsigned adv_held_length;

/* a whole packet for bluetoothd: waited for while its ring is full, given up when it does not empty it */
static void
deliver(const uint8_t *packet, unsigned length)
{
	for (unsigned waited = 0; !centauri_give(packet, length); waited++) {
		if (waited == 200) {
			rx_dropped++;
			return;
		}
		IOSleep(1);
	}
}

static void
wake(void)
{
	if (controller != NULL && controller->kick != NULL) {
		controller->kick();
	}
}

static void
reset(void)
{
	reset_wanted = true;
	wake();
}

static void
carry(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t said_at = 0;
	uint32_t said_sent = 0, said_received = 0;

	for (;;) {
		int length;
		uint64_t now = mach_absolute_time(), ns;

		/* what has gone each way, now and then while it moves (every 10 s at most) */
		absolutetime_to_nanoseconds(now - said_at, &ns);
		if (ns >= 10 * NSEC_PER_SEC && (sent != said_sent || received != said_received)) {
			say("bt: %u packets to the controller, %u from it, %u answered here; dropped %u bytes to it, %u packets from it; "
			    "%u scans asked for, %s, %u advertisements heard; channel %s\n", sent, received, answered_here, tx_dropped, rx_dropped,
			    scans, scan.running ? "scanning" : "not scanning", reports, centauri_ready() ? "open" : "closed");
			said_at = now;
			said_sent = sent;
			said_received = received;
		}

		/* what bluetoothd wrote: whole packets, to the controller or answered here */
		if (reset_wanted) {
			static const uint8_t hci_reset[4] = { BT_H4_COMMAND, 0x03, 0x0c, 0 };

			reset_wanted = false;
			(void)controller->send(hci_reset, sizeof(hci_reset));
		}
		for (;;) {
			unsigned n = centauri_take(to_controller, sizeof(to_controller));

			if (n == 0) {
				break;
			}
			trace_packet('>', to_controller, n);
			if (bt_opcode(to_controller, n) == 0x0c03) {
				memset(&scan, 0, sizeof(scan));
			}
			if (quirks & BT_Q_DUPLICATES) {
				scan.every = true;
				bt_seen_command(&seen, to_controller, n);
			}
			if ((quirks & BT_Q_SCAN) && bt_scan_plan(&scan, to_controller, n)) {
				scan.busy = true;
				scans++;
				trace_packet('~', scan.command[0], scan.length[0]);
				if (controller->send(scan.command[0], scan.length[0]) == 0) {
					sent++;
				} else {
					scan.busy = false;
					tx_dropped += n;
				}
				continue;
			}
			{
				uint16_t asked = 0;
				unsigned t = bt_translate(to_controller, n, quirks, translated, sizeof(translated), &asked);

				if (t > 0) {
					unsigned slot = 0;

					while (slot < PENDING && pending[slot].sent != 0) {
						slot++;
					}
					if (slot == PENDING) {
						slot = translations % PENDING;  /* (an answer never came: the oldest given up) */
					}
					pending[slot].sent = (uint16_t)(translated[1] | translated[2] << 8);
					pending[slot].asked = asked;
					if (translations++ < 4) {
						say("bt: bluetoothd's 0x%04x carried out as HCI's 0x%04x\n", asked, pending[slot].sent);
					}
					trace_packet('~', translated, t);
					if (controller->send(translated, t) == 0) {
						sent++;
					} else {
						pending[slot].sent = 0;
					}
					continue;
				}
			}
			if ((length = (int)bt_answer_here(to_controller, n, quirks, answer, sizeof(answer))) > 0) {
				answered_here++;
				trace_packet('=', answer, (unsigned)length);
				deliver(answer, (unsigned)length);
			} else if (controller->send(to_controller, n) == 0) {
				sent++;
				if (quirks & BT_Q_ADV_ADDRESS) {
					bt_adv_sent(&adv, to_controller, n);
				}
			} else {
				tx_dropped += n;
			}
		}
		/* what the controller says, a few packets at most, so that bluetoothd's packets are not kept waiting: an LE scan
		 * in a busy place has the controller send reports back to back, and a command to stop it would wait behind them.
		 * The first is waited for up to a second -- the UART's interrupt, or bluetoothd's write (kick), ends the wait --
		 * the rest not at all; 5 ms each with a controller that cannot be kicked (its receive is a poll) */
		for (unsigned k = 0; k < 8 && (length = controller->receive(from_controller, sizeof(from_controller),
		    controller->kick == NULL ? 5 : k == 0 ? 1000 : 0)) > 0;
		    k++) {
			received++;
			if (length >= 4 && from_controller[0] == BT_H4_EVENT && from_controller[1] == 0x3e &&
			    (from_controller[3] == 0x02 || from_controller[3] == 0x0d)) {
				reports++;
			}
			trace_packet('<', from_controller, (unsigned)length);
			if (bt_scan_answer(&scan, from_controller, (unsigned)length) == 1) {
				trace_packet('~', scan.command[scan.at], scan.length[scan.at]);
				if (controller->send(scan.command[scan.at], scan.length[scan.at]) == 0) {
					sent++;
				} else {
					uint8_t refused[7] = { BT_H4_EVENT, 0x0e, 4, 1, 0x1e, 0xff, 0x1f };

					scan.busy = false;
					deliver(refused, sizeof(refused));
				}
				continue;
			}
			for (unsigned slot = 0; slot < PENDING; slot++) {
				if (pending[slot].sent != 0 && bt_untranslate(from_controller, (unsigned)length, pending[slot].sent,
				    pending[slot].asked)) {
					pending[slot].sent = 0;
					break;
				}
			}
			if (quirks & BT_Q_ADV_ADDRESS) {
				unsigned c = 0;
				int what = bt_adv_answer(&adv, from_controller, (unsigned)length, adv_command, sizeof(adv_command), &c);

				if (what == BT_ADV_HOLD && (unsigned)length <= sizeof(adv_held)) {
					memcpy(adv_held, from_controller, (unsigned)length);
					adv_held_length = (unsigned)length;
					if (adv.given <= 8) {
						say("bt: advertising set %u made: given the random address bluetoothd asked for before\n",
						    adv_command[4]);
					}
					trace_packet('~', adv_command, c);
					if (controller->send(adv_command, c) == 0) {
						sent++;
						continue;
					}
					adv.giving = false;     /* (not sent: bluetoothd has its answer now) */
					adv_held_length = 0;
				} else if (what == BT_ADV_HOLD) {
					adv.giving = false;
				} else if (what == BT_ADV_RELEASE) {
					if (from_controller[6] != 0) {
						say("bt: advertising set %u refused its address: status %#x\n", adv_command[4],
						    from_controller[6]);
					}
					if (adv_held_length != 0) {
						deliver(adv_held, adv_held_length);
						adv_held_length = 0;
					}
					continue;
				}
			}
			if (bt_seen_before(&seen, from_controller, (unsigned)length)) {
				continue;
			}
			if (quirks & BT_Q_ADV_CHANNEL) {
				bt_adv_channel(from_controller, (unsigned)length, &adv_turn);
			}
			if ((length = (int)bt_rewrite(from_controller, (unsigned)length, quirks)) > 0) {
				deliver(from_controller, (unsigned)length);
			}
		}
	}
}

int
board_bt_start(const struct board_bt_controller *given)
{
	thread_t thread;

	if (controller != NULL) {
		return EBUSY;
	}
	PE_parse_boot_argn("bt_quirks", &quirks, sizeof(quirks));
	PE_parse_boot_argn("bt_trace", &trace, sizeof(trace));
	controller = given;
	if (!centauri_publish(wake, reset)) {
		controller = NULL;
		return ENOMEM;
	}
	if (kernel_thread_start(carry, NULL, &thread) != KERN_SUCCESS) {
		controller = NULL;
		return ENOMEM;
	}
	thread_deallocate(thread);
	say("bt: %s answers as the iPhone Duo's radio (bt_quirks=%#x)\n", controller->name, quirks);
	return 0;
}
