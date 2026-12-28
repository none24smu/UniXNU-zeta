/*
 * Bluetooth between Darwin's bluetoothd and a controller that is not Apple's: H4 packets, and what has to be
 * answered or changed on the way so that bluetoothd, which was written for Broadcom's and Apple's own
 * controllers, takes the controller it finds. Pure: no hardware, no locks; board/bt_host.c does the moving,
 * and a test runs these on a host (workbench/bt_hci_test.c, workbench/bt_wcn6750_test.c).
 *
 * What bluetoothd asks and what its parsers read was found by HakiOS's MediaTek port (hakios-mt6768,
 * redwood_btsk.c / redwood_mtkbt_skel.c) and by the OnePlus Nord 2 port of iOS built on it
 * (frxncyyy/ios-denniz, piece 0721), both under the Apple Public Source License 2.0, from bluetoothd's own
 * code and the phones' logs. Darwin 27's bluetoothd opens the same things (com.apple.uart.sk.bluetooth,
 * "marconi-bt" or "bluetooth", transport-encoding, local-mac-address).
 */
#ifndef BOARD_BT_HCI_H
#define BOARD_BT_HCI_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* H4: a packet's type, then its header; 1 command, 2 ACL data, 3 SCO data, 4 event, 5 ISO data */
#define BT_H4_COMMAND           1
#define BT_H4_ACL               2
#define BT_H4_SCO               3
#define BT_H4_EVENT             4
#define BT_H4_ISO               5
#define BT_H4_MOST              (5 + 0x3fff)    /* the longest packet there is (ISO) */

/* What is answered or changed, a bit each (bt_quirks=, default BT_Q_DEFAULT) */
#define BT_Q_VENDOR             0x01u   /* Broadcom's and Apple's vendor commands (OGF 0x3f) answered done, with the data
                                         * bluetoothd's parsers read after the status; never sent to the controller */
#define BT_Q_ERRDATA            0x02u   /* Read/Write Default Erroneous Data Reporting answered (the controller may not have it:
                                         * bluetoothd's HCI initialisation ends with it, and fails without it) */
#define BT_Q_LE_COMMANDS        0x04u   /* Read Local Supported Commands: the LE commands bluetoothd counts on, and the two above, said */
#define BT_Q_VENDOR_EVENTS      0x08u   /* the controller's own vendor events (0xff) not handed on: bluetoothd takes them for Broadcom's */
#define BT_Q_LEGACY_LE          0x10u   /* LE Read Periodic Advertiser List Size answered: the one extended-advertising command of the
                                         * initialisation, after which a controller may refuse legacy LE scanning (Core 5.x, Vol 4 E 3.1.1) */
#define BT_Q_DEBUG_LOG          0x20u   /* a Qualcomm controller's own log, ACL packets on handle 0x2edc (Linux's hci_qca.c, QCA_DEBUG_HANDLE),
                                         * not handed on: bluetoothd would take them for a connection's data */
#define BT_Q_SCAN               0x40u   /* Broadcom's multi-core LE scan (0xff42, 0xff3e) carried out as HCI's extended scan
                                         * (0x2041, 0x2042): bt_translate */
#define BT_Q_ADV_ADDRESS        0x80u   /* an advertising set's random address asked for before the set is made kept, and given it once it
                                         * is (bt_adv_*) */
#define BT_Q_ADV_CHANNEL        0x100u  /* an advertisement's radio channel said where Apple's controllers say it: bt_adv_channel */
#define BT_Q_DUPLICATES         0x200u  /* repeated advertisements kept back here, as Apple's controllers do it: bt_seen_* */
#define BT_Q_DEFAULT            (BT_Q_VENDOR | BT_Q_ERRDATA | BT_Q_LE_COMMANDS | BT_Q_VENDOR_EVENTS | BT_Q_LEGACY_LE | BT_Q_DEBUG_LOG | \
                                 BT_Q_SCAN | BT_Q_ADV_ADDRESS | BT_Q_ADV_CHANNEL | BT_Q_DUPLICATES)

/* A whole packet's length from its first bytes: 0 while there are too few of them to say, or for a type there is not */
static inline unsigned
bt_h4_length(const uint8_t *b, unsigned have)
{
	if (have < 1) {
		return 0;
	}
	switch (b[0]) {
	case BT_H4_COMMAND:
	case BT_H4_SCO:
		return have >= 4 ? 4u + b[3] : 0;
	case BT_H4_ACL:
		return have >= 5 ? 5u + (b[3] | ((unsigned)b[4] << 8)) : 0;
	case BT_H4_EVENT:
		return have >= 3 ? 3u + b[2] : 0;
	case BT_H4_ISO:
		return have >= 5 ? 5u + ((b[3] | ((unsigned)b[4] << 8)) & 0x3fff) : 0;
	default:
		return 0;
	}
}

/*
 * What a host wrote, a run of bytes in a queue of ROOM: the length of the whole packet at its head; 0 while it is not
 * all there yet; -1 when the run cannot be a host's packets (an event, which only a controller sends; a type there is
 * not; a packet longer than the queue, which would never be whole there) and is to be thrown away.
 */
static inline int
bt_h4_from_host(const uint8_t *q, unsigned have, unsigned room)
{
	unsigned n = bt_h4_length(q, have);

	if (have == 0) {
		return 0;
	}
	if (q[0] == BT_H4_EVENT || (have >= 5 && n == 0) || n > room) {
		return -1;
	}
	return n <= have ? (int)n : 0;           /* (n is 0 while its header is not all there) */
}

/* a command's opcode (H4 type 1), 0 for anything else */
static inline uint16_t
bt_opcode(const uint8_t *c, unsigned n)
{
	return n >= 4 && c[0] == BT_H4_COMMAND ? (uint16_t)(c[1] | (c[2] << 8)) : 0;
}

/* Command Complete for OPCODE with status 0 and DATA zero bytes after it, the first FIRST: into EVENT, its length */
static inline unsigned
bt_command_complete(uint8_t *event, unsigned room, uint16_t opcode, unsigned data, int first)
{
	if (room < 7 + data || data > 255 - 4) {
		return 0;
	}
	event[0] = BT_H4_EVENT;
	event[1] = 0x0e;
	event[2] = (uint8_t)(4 + data);
	event[3] = 1;                           /* (the controller may take one more command) */
	event[4] = (uint8_t)opcode;
	event[5] = (uint8_t)(opcode >> 8);
	event[6] = 0;
	memset(event + 7, 0, data);
	if (data != 0 && first >= 0) {
		event[7] = (uint8_t)first;
	}
	return 7 + data;
}

/*
 * What iOS 27.1's bluetoothd (MobileBluetooth-2700.51.1.3) reads after the status of a vendor command's answer, for the
 * commands it sends Apple's own controllers ("ACI", chosen by BT_CHIP="ACI BT"). Made from bluetoothd's code: every
 * sender run in an emulator (its opcode, first parameter byte and parser), and what each parser asserts
 * ByteStream_NumReadBytesAvail(*pBs) >= N for, summed. A parser that reads less than a longer answer leaves the rest.
 * Byte streams get sixteen (one byte or none is dropped: "VSC stall detected"). A sub-command of -1 is any.
 * Anything not here reads the status alone. An answer too short makes bluetoothd leave, and SpringBoard waits for it.
 */
struct bt_vendor_answer {
	uint16_t opcode;
	int16_t sub;
	uint16_t length;
};

static const struct bt_vendor_answer bt_vendor_answers[] = {
{ 0xfc00,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfd1a,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfd2a,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfd31,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfd33,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfd3a,   -1,   1 },	/* _ACI_CreateMultiAdvInstParser */
	{ 0xfd5d,   -1,  16 },	/* _ACI_ReadIpaEpaCountEventParser */
	{ 0xfd73,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfd75,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfd9c,   -1, 128 },	/* _ACI_LowPowerCoreStatsEventParser */
	{ 0xfda4,   -1,  16 },	/* _ACI_ReadTransportSwitchStatsEventParser */
	{ 0xfdb5,   -1,   1 },	/* _ACI_U8EventParser */
	{ 0xfde1,   -1,   2 },	/* _ACI_U8EventParser */
	{ 0xfdf6, 0x01,   1 },	/* _ACI_AdvBufConfigEventParser */
	{ 0xfdf6, 0x02,   5 },	/* _ACI_AdvBufReadCommandEventParser */
	{ 0xfdf6, 0x03,   1 },	/* _ACI_MatchTableConfigEventParser */
	{ 0xfdf6, 0x04,   1 },	/* _ACI_MatchTableParamsEventParser */
	{ 0xfdf6, 0x05,   1 },	/* _ACI_MatchBufferConfigEventParser */
	{ 0xfdf6, 0x06,   2 },	/* _ACI_MatchBufferReadEventParser */
	{ 0xfdf6, 0x07,   1 },	/* _ACI_AdvBufMatchControlEventParser */
	{ 0xfdf6, 0x08,   1 },	/* _ACI_AdvBufConfigTimeSliceEventParser */
	{ 0xfdf6, 0x09,   1 },	/* _ACI_AdvBufRSSIBinsThresholdEventParser */
	{ 0xfdf6, 0x0a,   1 },	/* _ACI_MatchTableConfigV2EventParser */
	{ 0xfdf6, 0x0b,   1 },	/* _ACI_MatchTableParamsExtendedEventParser */
	{ 0xfdf6, 0x0c,   3 },	/* _ACI_AdvBufExtFilterConfigEventParser */
	{ 0xfdf6, 0x0d,   1 },	/* _ACI_AdvBufConfigWithCriteriaEventParser */
	{ 0xfdf9,   -1,   2 },	/* _ACI_U8EventParser */
	{ 0xfdfc,   -1,   4 },	/* _ACI_ReadRawRssiEventParser */
	{ 0xfe01,   -1,   3 },	/* _ACI_SCOBufferSizeControlEventParser */
	{ 0xfe35,   -1,   2 },	/* _ACI_GetExtendedAdvNumDroppedEventParser */
	{ 0xfe37,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfe8c,   -1,   1 },	/* _ACI_U8EventParser */
	{ 0xfe8d,   -1,   1 },	/* _ACI_U8EventParser */
	{ 0xfe8e,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfe9e,   -1,   3 },	/* _ACI_FastLeConnectionReadLocalCachedInfoEventParser */
	{ 0xfea1,   -1,   5 },	/* _ACI_ReadRxChainsRSSIEventParser */
	{ 0xfeae,   -1,   8 },	/* _ACI_PropLocalFeaturesExtendedEventParser */
	{ 0xfeb3,   -1,   1 },	/* _ACI_U8EventParser */
	{ 0xfeb9,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xfebd,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xff0c,   -1,   5 },	/* _ACI_QueryClassicConnectionModeParser */
	{ 0xff3c,   -1,  13 },	/* _ACI_GetConnectionTaggingInfoEventParser */
	{ 0xff3d,   -1,   1 },	/* _ACI_U8EventParser */
	{ 0xff4d,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xff50,   -1,  16 },	/* _ACI_ByteStreamEventParser */
	{ 0xff78,   -1,  12 },	/* _ACI_HRBReadEnhancedTransmitPowerLevelEventParser */
	{ 0xff7f,   -1,  10 },	/* _ACI_HRBReadAFHChannelMapEventParser */
	{ 0xffa3,   -1,   4 },	/* _ACI_PropLocalFeaturesEventParser */
	{ 0xffa4,   -1,   6 },	/* _ACI_PropRemoteFeaturesEventParser */
	{ 0xffe6,   -1,  56 },	/* _ACI_ReadDetailedPowerProfileStatsEventParser */
	{ 0xfff8,   -1,  16 },	/* _ACI_GetFWVersionsEventParser */
};

/* The bytes after the status bluetoothd's parser reads in the answer to vendor command OP with first parameter SUB */
static inline unsigned
bt_vendor_answer_length(uint16_t op, int sub)
{
	unsigned any = 0;

	for (unsigned i = 0; i < sizeof(bt_vendor_answers) / sizeof(bt_vendor_answers[0]); i++) {
		if (bt_vendor_answers[i].opcode != op) {
			continue;
		}
		if (bt_vendor_answers[i].sub == sub) {
			return bt_vendor_answers[i].length;
		}
		if (bt_vendor_answers[i].sub == -1) {
			any = bt_vendor_answers[i].length;
		}
	}
	return any;
}

/*
 * A command bluetoothd wrote: the answer it gets from the kernel instead of the controller, into EVENT, its length;
 * 0: the command goes to the controller.
 */
static inline unsigned
bt_answer_here(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *event, unsigned room)
{
	uint16_t op = bt_opcode(c, n);

	if (op == 0) {
		return 0;
	}
	if ((op == 0x0c5a || op == 0x0c5b) && (quirks & BT_Q_ERRDATA)) {
		/* Read (0x0c5a): status, then the mode, 0, reporting off -- which is what a controller without it does */
		return bt_command_complete(event, room, op, op == 0x0c5a ? 1 : 0, 0);
	}
	if (op == 0x204a && (quirks & BT_Q_LEGACY_LE)) {
		return bt_command_complete(event, room, op, 1, 0x10);   /* (sixteen, what one such controller said itself) */
	}
	if ((op >> 10) != 0x3f || !(quirks & BT_Q_VENDOR)) {
		return 0;
	}
	/*
	 * A vendor command: done, with as many bytes after the status as bluetoothd's parser of its answer reads, zeros
	 * (bt_vendor_answer_length). 0xfc00 (the factory calibration table) has its table's number first, as the MediaTek
	 * port found (64 bytes, 0x51). (Write_BD_ADDR, 0xfc01, is among the status-only ones: the controller keeps the address
	 * the NVM gave it, which is Darwin's.)
	 */
	{
		uint8_t sub = n >= 5 ? c[4] : 0;

		if (op == 0xfc00) {
			return bt_command_complete(event, room, op, 64, sub != 0 ? sub : 0x51);
		}
		/* (the answers of 0xfdf6, the advertising buffers and match tables, begin with the sub-command, which bluetoothd's
		 * parsers check: "SubOpcode Incorrect", and the match table it sets up for a scan taken for failed) */
		return bt_command_complete(event, room, op, bt_vendor_answer_length(op, n >= 5 ? (int)sub : -1), op == 0xfdf6 ? sub : -1);
	}
}

/*
 * Scanning. bluetoothd takes this phone for an iPhone 11 and its controller for that iPhone's Broadcom chip (by the
 * device type, MGIsDeviceOfType), and scans the way that chip does, through two vendor commands of its multi-core scan
 * -- which a controller that is not Broadcom's would only be told were done, and would never scan. They are carried out
 * as HCI's own extended scan, which the controller runs (bluetoothd's senders, bluetoothd+0xe9db8 and +0xeab04):
 *   0xff42 OlympicLESetScanParametersMultiCore: own address type, filter policy, PHYs (a mask of 1M, 2M, coded), two
 *          bytes of the chip's cores, then for each PHY its scan type, interval and window (16 bits each) and a third
 *          16-bit value for the other core  ->  0x2041 LE_Set_Extended_Scan_Parameters, the cores' bytes left out;
 *   0xff3e OlympicLESetScanEnable: a byte whose bit 0 enables, one, one that filters duplicates (0 or 1), two more,
 *          then the duration and the period (16 bits each)  ->  0x2042 LE_Set_Extended_Scan_Enable.
 * The controller's Command Complete of the HCI command goes back to bluetoothd as the vendor command's (bt_rewrite,
 * with what bt_translate left in *ORIGINAL). Its advertising reports (LE Extended Advertising Report) bluetoothd's
 * event mask lets through as they are.
 */
static inline unsigned
bt_translate(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *out, unsigned room, uint16_t *original)
{
	uint16_t op = bt_opcode(c, n);

	if (!(quirks & BT_Q_SCAN) || n < 4 || n != 4u + c[3]) {
		return 0;
	}
	if (op == 0xff42 && n >= 4 + 5) {
		unsigned phys = c[6] & 7, count = (phys & 1) + ((phys >> 1) & 1) + ((phys >> 2) & 1), at = 9, length = 4;

		if (count == 0 || n < 9 + 7 * count || room < 4 + 3 + 5 * count) {
			return 0;
		}
		out[0] = BT_H4_COMMAND;
		out[1] = 0x41;
		out[2] = 0x20;
		out[length++] = c[4];
		out[length++] = c[5];
		out[length++] = (uint8_t)phys;
		for (unsigned i = 0; i < count; i++, at += 7) {
			memcpy(out + length, c + at, 5);        /* type, interval, window */
			length += 5;
		}
		out[3] = (uint8_t)(length - 4);
		*original = op;
		return length;
	}
	if (op == 0xff3e && n >= 4 + 9 && room >= 4 + 6) {
		uint8_t filter = c[6] ? 1 : 0;

		out[0] = BT_H4_COMMAND;
		out[1] = 0x42;
		out[2] = 0x20;
		out[3] = 6;
		out[4] = c[4] & 1;
		out[5] = filter;
		out[6] = c[9];                          /* duration (bluetoothd writes it before the period) */
		out[7] = c[10];
		out[8] = c[11];                         /* period */
		out[9] = c[12];
		*original = op;
		return 10;
	}
	return 0;
}

/*
 * The iPhone Duo's own scan command, 0xff1e _ACI_LeSetScanEnableWithParameters: start, change or stop in one command, for the four
 * receivers of its radio at once (bluetoothd's builder, bluetoothd+0x8a12c, and sender, +0x2c44a8). After the header:
 *   0       0 stop (all zeros follow), 2 start or change;  1  filter duplicates;  2  always 2
 *   3, 5    duration and period (16 bits each);  7  the receivers in use, a bit each: main, low power, scan (amplifier on, off)
 *   8..13   how reports are made (signal thresholds and the like), which HCI's scan does not have
 *   then for each of the four: own address type, filter policy, PHYs (bit 0 1M, bit 2 coded), 0,
 *           and for each PHY: scan type, interval, window (16 bits each), a percentage.
 * This controller has one receiver: it is given the windows of all of them together, at most the interval, which is the time
 * the iPhone's listens in all.  HCI has it in up to three commands, one after the other: a scan that runs is stopped (Core 5.x,
 * Vol 4 E 7.8.64: its parameters cannot be changed while it does), then 0x2041, then 0x2042.
 */
struct bt_scan {
	uint8_t command[3][20];
	uint8_t length[3];
	unsigned count, at;                     /* the commands there are, the one that is at the controller */
	bool running;                           /* the controller scans */
	bool busy;                              /* bluetoothd waits for the answer to 0xff1e */
	bool every;                             /* the controller is to tell the repeats too: bt_seen_* keeps them back */
};

static inline unsigned
bt_scan_enable(uint8_t *out, bool on, uint8_t filter, const uint8_t *times)
{
	static const uint8_t none[4];

	out[0] = BT_H4_COMMAND;
	out[1] = 0x42;
	out[2] = 0x20;
	out[3] = 6;
	out[4] = on;
	out[5] = filter;
	memcpy(out + 6, on ? times : none, 4);
	return 10;
}

/* 0xff1e into the HCI commands that do it: false when it is not one, or says nothing that can be done */
static inline bool
bt_scan_plan(struct bt_scan *s, const uint8_t *c, unsigned n)
{
	const uint8_t *p = c + 4;
	unsigned at = 14, length = 7, phys = 0;
	uint32_t type[2] = { 0, 0 }, interval[2] = { 0, 0 }, window[2] = { 0, 0 };
	uint8_t address = 0, policy = 0;
	bool first = true;

	if (bt_opcode(c, n) != 0xff1e || n != 4u + c[3] || n < 4 + 14) {
		return false;
	}
	s->count = s->at = 0;
	if (p[0] == 0) {
		s->length[s->count++] = (uint8_t)bt_scan_enable(s->command[0], false, 0, NULL);
		return true;
	}
	for (unsigned receiver = 0; receiver < 4; receiver++) {
		const uint8_t *r = c + 4 + at;

		if (at + 4 > n - 4) {
			return false;
		}
		at += 4;
		for (unsigned k = 0; k < 2; k++) {
			if (!(r[2] & (k == 0 ? 1 : 4))) {
				continue;
			}
			if (at + 6 > n - 4) {
				return false;
			}
			if (p[7] & (1u << receiver)) {
				const uint8_t *q = c + 4 + at;
				uint32_t every = q[1] | (uint32_t)q[2] << 8, listens = q[3] | (uint32_t)q[4] << 8;

				if (first) {
					address = r[0];
					policy = r[1];
					first = false;
				}
				phys |= k == 0 ? 1 : 4;
				type[k] |= q[0] & 1;    /* (active when one of them is) */
				if (interval[k] == 0 || every < interval[k]) {
					interval[k] = every;
				}
				window[k] += listens;
			}
			at += 6;
		}
	}
	if (phys == 0) {
		return false;
	}
	if (s->running) {
		s->length[s->count] = (uint8_t)bt_scan_enable(s->command[s->count], false, 0, NULL);
		s->count++;
	}
	{
		uint8_t *o = s->command[s->count];

		o[0] = BT_H4_COMMAND;
		o[1] = 0x41;
		o[2] = 0x20;
		o[4] = address;
		o[5] = policy;
		o[6] = (uint8_t)phys;
		for (unsigned k = 0; k < 2; k++) {
			uint32_t listens = window[k] > interval[k] ? interval[k] : window[k];

			if (!(phys & (k == 0 ? 1 : 4))) {
				continue;
			}
			o[length++] = (uint8_t)type[k];
			o[length++] = (uint8_t)interval[k];
			o[length++] = (uint8_t)(interval[k] >> 8);
			o[length++] = (uint8_t)listens;
			o[length++] = (uint8_t)(listens >> 8);
		}
		o[3] = (uint8_t)(length - 4);
		s->length[s->count++] = (uint8_t)length;
	}
	s->length[s->count] = (uint8_t)bt_scan_enable(s->command[s->count], true, p[1] && !s->every ? 1 : 0, p + 3);
	s->count++;
	return true;
}

/*
 * A packet from the controller while a 0xff1e is being done: 0 not about it; 1 taken, the next command (at) is to be sent;
 * 2 it is done or was refused, and the packet is now bluetoothd's answer.
 */
static inline int
bt_scan_answer(struct bt_scan *s, uint8_t *p, unsigned n)
{
	uint8_t *c = s->command[s->at];
	uint8_t status;

	if (!s->busy || s->at >= s->count || n < 7 || p[0] != BT_H4_EVENT || p[1] != 0x0e || p[4] != c[1] || p[5] != c[2]) {
		return 0;
	}
	status = p[6];
	if (c[1] == 0x42) {
		if (c[4] == 0) {
			s->running = false;
			status = 0;                     /* (one that did not scan is stopped as well) */
		} else if (status == 0) {
			s->running = true;
		}
	}
	if (status == 0 && s->at + 1 < s->count) {
		s->at++;
		return 1;
	}
	p[4] = 0x1e;
	p[5] = 0xff;
	p[6] = status;
	s->busy = false;
	return 2;
}

/* A Command Complete or Command Status of TRANSLATED (an HCI opcode bt_translate sent): given ORIGINAL's opcode */
static inline bool
bt_untranslate(uint8_t *p, unsigned n, uint16_t translated, uint16_t original)
{
	unsigned at;

	if (n >= 6 && p[0] == BT_H4_EVENT && p[1] == 0x0e) {
		at = 4;                                 /* credits, then the opcode */
	} else if (n >= 7 && p[0] == BT_H4_EVENT && p[1] == 0x0f) {
		at = 5;                                 /* status, credits, then the opcode */
	} else {
		return false;
	}
	if ((uint16_t)(p[at] | p[at + 1] << 8) != translated) {
		return false;
	}
	p[at] = (uint8_t)original;
	p[at + 1] = (uint8_t)(original >> 8);
	return true;
}

/*
 * A packet from the controller, changed in place for bluetoothd: its length after, 0 when it is not to be handed on.
 */
static inline unsigned
bt_rewrite(uint8_t *p, unsigned n, uint32_t quirks)
{
	if (n >= 3 && p[0] == BT_H4_EVENT && p[1] == 0xff && (quirks & BT_Q_VENDOR_EVENTS)) {
		return 0;
	}
	if (n >= 5 && p[0] == BT_H4_ACL && p[1] == 0xdc && p[2] == 0x2e && (quirks & BT_Q_DEBUG_LOG)) {
		return 0;
	}
	/* Read Local Supported Commands (0x1002): 64 bytes of bits after the status */
	if ((quirks & BT_Q_LE_COMMANDS) && n >= 7 + 64 && p[0] == BT_H4_EVENT && p[1] == 0x0e && p[2] >= 4 + 64 && p[4] == 0x02 &&
	    p[5] == 0x10 && p[6] == 0) {
		static const uint8_t le[4] = { 0xf7, 0xff, 0xff, 0x7f };        /* octets 25 to 28: the LE commands of 4.0 to 4.2 */

		for (unsigned i = 0; i < 4; i++) {
			p[7 + 25 + i] |= le[i];
		}
		p[7 + 24] |= 0x60;                      /* LE Read Buffer Size, LE Read Local Supported Features */
		if (quirks & BT_Q_ERRDATA) {
			p[7 + 18] |= 0x0c;              /* Read/Write Default Erroneous Data Reporting: answered by bt_answer_here() */
		}
	}
	return n;
}

/*
 * The radio channel of an advertisement. Apple's controllers say it in the LE Extended Advertising Report, in the six low
 * bits of Event_Type's upper byte, which the specification reserves (Core 5.x, Vol 4 E 7.7.65.13) and a Qualcomm controller
 * leaves 0. bluetoothd then takes the channel to be 40, which is none of the three there are to advertise on, and nearbyd,
 * which works out from these reports how near a device is, throws the report away ("invalid Channel"): AirPods held to the
 * phone are heard and listed, but never found near, and their card never comes. The controller does not tell which of the
 * three channels it heard a report on; an advertiser sends on 37, 38 and 39 in turn, so they are given in turn.
 */
static inline void
bt_adv_channel(uint8_t *p, unsigned n, uint32_t *turn)
{
	unsigned at = 5;

	if (n < 5 || p[0] != BT_H4_EVENT || p[1] != 0x3e || p[3] != 0x0d) {
		return;
	}
	for (unsigned left = p[4]; left != 0 && at + 24 <= n; left--) {
		if ((p[at + 1] & 0x3f) == 0) {
			p[at + 1] |= (uint8_t)(37 + (*turn)++ % 3);
		}
		at += 24u + p[at + 23];
	}
}

/*
 * Repeated advertisements. bluetoothd asks for a scan "without duplicates" (0xff1e, second byte) and then counts on Apple's
 * filter (0xfdc0, "extended duplicate filter"): an advertisement whose contents changed is told again, and bluetoothd has the
 * filter forget -- all of it (0xff3f), a device (0xff40), or the advertisements of a kind of Apple's (0xff47: how many, eight
 * times an address type and address, the kind, the rule; "clearDuplicateFilterCache ... type 7" for AirPods). A Qualcomm
 * controller's filter knows only addresses and forgets nothing before the scan starts anew: AirPods that were heard once are
 * not heard of again when their case is opened. So the controller is asked for everything, and this keeps back the repeats.
 */
#ifndef BT_SEEN
#define BT_SEEN                 512u    /* the advertisements remembered: past them the oldest is forgotten, and told again */
#endif

struct bt_seen {
	bool on;
	unsigned next;
	uint64_t told[BT_SEEN];                 /* what an advertisement's bytes come to; its kind of Apple's in the low byte, or 0xff */
};

/* the advertisements of a KIND of Apple's forgotten, or all of them (0xff) */
static inline void
bt_seen_forget(struct bt_seen *s, uint8_t kind)
{
	for (unsigned i = 0; i < BT_SEEN; i++) {
		if (kind == 0xff || (uint8_t)s->told[i] == kind) {
			s->told[i] = 0;
		}
	}
}

/* A command of bluetoothd's, seen on its way */
static inline void
bt_seen_command(struct bt_seen *s, const uint8_t *c, unsigned n)
{
	const uint16_t op = bt_opcode(c, n);

	if (op == 0xff1e && n >= 4 + 2 && c[4] != 0) {
		s->on = c[5] != 0;
		bt_seen_forget(s, 0xff);
	} else if (op == 0xff3f || op == 0xff40) {
		bt_seen_forget(s, 0xff);
	} else if (op == 0xff47 && n >= 4 + 59) {
		bt_seen_forget(s, c[4 + 57]);
	}
}

/* An LE Extended Advertising Report as the controller sent it: whether bluetoothd was told the same before */
static inline bool
bt_seen_before(struct bt_seen *s, const uint8_t *p, unsigned n)
{
	uint64_t h = 0xcbf29ce484222325ull;
	uint8_t kind = 0xff;

	if (!s->on || n < 5 + 24 || p[0] != BT_H4_EVENT || p[1] != 0x3e || p[3] != 0x0d || p[4] != 1) {
		return false;                           /* (a report of several is told as it is) */
	}
	for (unsigned i = 5; i < n; i++) {
		h = i == 18 ? h : (h ^ p[i]) * 0x100000001b3ull;        /* (18: the signal's strength) */
	}
	for (unsigned at = 29; at + 5 <= n && p[at] != 0; at += 1u + p[at]) {
		if (p[at] >= 4 && p[at + 1] == 0xff && p[at + 2] == 0x4c && p[at + 3] == 0) {
			kind = p[at + 4];
			break;
		}
	}
	h = (h | 1ull << 63) - (uint8_t)h + kind;
	for (unsigned i = 0; i < BT_SEEN; i++) {
		if (s->told[i] == h) {
			return true;
		}
	}
	s->told[s->next++ % BT_SEEN] = h;
	return false;
}

/*
 * Advertising sets. At its start bluetoothd gives five of its advertising sets their random addresses (LE Set
 * Advertising Set Random Address, 0x2035, handles 0, 1, 2, 4, 5) before any of them is made (LE Set Extended
 * Advertising Parameters, 0x2036) -- which the Broadcom controller it takes this one for allows, and which Core 5.x
 * (Vol 4 E 7.8.52) has a controller refuse: Unknown Advertising Identifier (0x42), from this one five times at every
 * start (logs/172455-run.log in hakios-sm7325). Here such a refusal goes back as done, the address is kept, and the set
 * is given it the moment it is made: the answer to its 0x2036 is held while 0x2035 goes to the controller again, then
 * handed on, before bluetoothd can enable the set (it waits for that answer; this controller takes one command at a
 * time, and bluetoothd sends one at a time, so the last 0x2035 and 0x2036 sent are the ones answered). A set removed
 * (0x203c), all of them (0x203d) or the controller reset (0x0c03) has its kept address forgotten.
 */
#define BT_ADV_SETS             16u

struct bt_adv {
	uint8_t address[BT_ADV_SETS][6];        /* the address each set waits to be given */
	uint32_t kept;                          /* a bit a set whose address waits */
	uint8_t asked[6];                       /* the address of the last 0x2035 bluetoothd sent */
	uint8_t asked_set, made_set;            /* the sets of the last 0x2035 and 0x2036 bluetoothd sent */
	bool giving;                            /* a 0x2035 of ours is at the controller: its answer is not bluetoothd's */
	uint32_t given;                         /* how many addresses were given late */
};

/* A command bluetoothd sent the controller, seen on its way */
static inline void
bt_adv_sent(struct bt_adv *a, const uint8_t *c, unsigned n)
{
	switch (bt_opcode(c, n)) {
	case 0x2035:
		if (n >= 4 + 7) {
			a->asked_set = c[4];
			memcpy(a->asked, c + 5, 6);
		}
		break;
	case 0x2036:
		if (n >= 4 + 1) {
			a->made_set = c[4];
		}
		break;
	case 0x203c:
		if (n >= 4 + 1 && c[4] < BT_ADV_SETS) {
			a->kept &= ~(1u << c[4]);
		}
		break;
	case 0x203d:
	case 0x0c03:
		a->kept = 0;
		break;
	default:
		break;
	}
}

#define BT_ADV_PASS             0       /* hand the packet on (it may have been changed) */
#define BT_ADV_HOLD             1       /* keep it back: the command made into COMMAND goes to the controller first */
#define BT_ADV_RELEASE          2       /* the answer to that command: not handed on; what was kept back is, now */

/* A packet from the controller: what is to be done with it; COMMAND (of ROOM) and *LENGTH the command to send for HOLD */
static inline int
bt_adv_answer(struct bt_adv *a, uint8_t *p, unsigned n, uint8_t *command, unsigned room, unsigned *length)
{
	uint16_t op;

	if (n < 7 || p[0] != BT_H4_EVENT || p[1] != 0x0e) {
		return BT_ADV_PASS;
	}
	op = (uint16_t)(p[4] | p[5] << 8);
	if (op == 0x2035 && a->giving) {
		a->giving = false;
		return BT_ADV_RELEASE;
	}
	if (op == 0x2035 && p[6] == 0x42 && a->asked_set < BT_ADV_SETS) {
		memcpy(a->address[a->asked_set], a->asked, 6);
		a->kept |= 1u << a->asked_set;
		p[6] = 0;
		return BT_ADV_PASS;
	}
	if (op == 0x2036 && a->made_set < BT_ADV_SETS && (a->kept & (1u << a->made_set))) {
		a->kept &= ~(1u << a->made_set);
		if (p[6] != 0 || room < 4 + 7) {
			return BT_ADV_PASS;     /* (not made: what it was asked waits no more either) */
		}
		command[0] = BT_H4_COMMAND;
		command[1] = 0x35;
		command[2] = 0x20;
		command[3] = 7;
		command[4] = a->made_set;
		memcpy(command + 5, a->address[a->made_set], 6);
		*length = 4 + 7;
		a->giving = true;
		a->given++;
		return BT_ADV_HOLD;
	}
	return BT_ADV_PASS;
}

#endif /* BOARD_BT_HCI_H */
