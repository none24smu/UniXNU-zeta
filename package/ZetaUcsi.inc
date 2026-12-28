/*
 * The USB-C port as its controller in the PM8350B sees it. The DSP runs the controller's program and speaks UCSI (USB Type-C Connector
 * System Software Interface) over the battery manager's channel, owner 32779: the 48 bytes of UCSI's registers are read and written as a
 * whole (Android's ucsi_glink.c), and a notice carries CCI. Owner 32780 tells which way round the plug is and which other mode it is in
 * (altmode-glink.c). The thread here keeps zeta_port current: once at the start, then whenever the DSP tells of a change.
 */
#define UCSI_OWNER              32779
#define PAN_OWNER               32780
#define UCSI_READ               0x11
#define UCSI_WRITE              0x12
#define UCSI_NOTICE             0x13
#define PAN_WRITE               0x15
#define PAN_NOTICE              0x16
#define PAN_ENABLE              0x10
#define PAN_ACK                 0x11

#define UCSI_BYTES              48
#define UCSI_AT_CCI             4
#define UCSI_AT_CONTROL         8
#define UCSI_AT_IN              16
#define UCSI_AT_OUT             32

#define CCI_LENGTH(c)           ((c) >> 8 & 0xff)
#define CCI_PORT(c)             ((c) >> 1 & 0x7f)
#define CCI_NOT_SUPPORTED       (1u << 25)
#define CCI_ACKNOWLEDGED        (1u << 29)
#define CCI_ERROR               (1u << 30)
#define CCI_COMPLETE            (1u << 31)

#define UCSI_ACK_CC_CI          0x04ull
#define UCSI_SET_NOTICES        0x05ull
#define UCSI_GET_CAPABILITY     0x06ull
#define UCSI_GET_PORT_ABILITY   0x07ull
#define UCSI_GET_PDOS           0x10ull
#define UCSI_GET_CABLE          0x11ull
#define UCSI_GET_PORT_STATUS    0x12ull
#define UCSI_GET_ERROR          0x13ull
#define UCSI_PORT               (1ull << 16)

struct ucsi_registers {
	uint32_t owner, type, opcode;
	uint8_t bytes[UCSI_BYTES];
	uint32_t result;
};

static struct {
	volatile uint32_t reads, writes, notices, changes, pan_answers, pan_notices, completes, cci;
	uint32_t result;
	uint8_t bytes[UCSI_BYTES], pan[16];
	uint32_t pan_opcode;
	volatile bool runs;
} ucsi;

static struct zeta_port_state zeta_port;
void (*volatile zeta_port_told)(const struct zeta_port_state *port);
/* a command from the kernel shell, for the thread to give */
static volatile uint64_t ucsi_asked;

/* From the link's thread. True: it was one of the port's messages. */
static bool
port_input(const uint8_t *data, uint32_t length)
{
	uint32_t head[3];

	if (length < 12) {
		return false;
	}
	memcpy(head, data, 12);
	if (head[0] == UCSI_OWNER) {
		if (head[2] == UCSI_READ && length >= 12 + UCSI_BYTES + 4) {
			memcpy(ucsi.bytes, data + 12, UCSI_BYTES);
			memcpy(&ucsi.result, data + 12 + UCSI_BYTES, 4);
			os_atomic_inc(&ucsi.reads, release);
		} else if (head[2] == UCSI_WRITE && length >= 16) {
			memcpy(&ucsi.result, data + 12, 4);
			os_atomic_inc(&ucsi.writes, release);
		} else if (head[2] == UCSI_NOTICE && length >= 16) {
			uint32_t cci;

			memcpy(&cci, data + 12, 4);
			ucsi.cci = cci;
			if (cci & (CCI_ACKNOWLEDGED | CCI_COMPLETE)) {
				os_atomic_inc(&ucsi.completes, release);
			}
			if (CCI_PORT(cci) != 0) {
				os_atomic_inc(&ucsi.changes, release);
			}
			os_atomic_inc(&ucsi.notices, release);
		}
		return true;
	}
	if (head[0] == PAN_OWNER) {
		if ((head[2] & 0xff) == PAN_NOTICE && length >= 28) {
			memcpy(ucsi.pan, data + 12, 16);
			ucsi.pan_opcode = head[2];
			os_atomic_inc(&ucsi.pan_notices, release);
		} else {
			os_atomic_inc(&ucsi.pan_answers, release);
		}
		return true;
	}
	return false;
}

static bool
moved(volatile uint32_t *counter, uint32_t before, unsigned limit_ms)
{
	for (unsigned ms = 0; os_atomic_load(counter, acquire) == before; ms++) {
		if (ms >= limit_ms || !glink.up) {
			return false;
		}
		sleep_ms(1);
	}
	return true;
}

static bool
ucsi_read(uint8_t *out)
{
	const uint32_t q[3] = { UCSI_OWNER, 1, UCSI_READ }, before = os_atomic_load(&ucsi.reads, acquire);

	if (glink_send(&glink.channel[CHANNEL_PMIC], q, sizeof(q)) != 0 || !moved(&ucsi.reads, before, 1000) || ucsi.result != 0) {
		return false;
	}
	memcpy(out, ucsi.bytes, UCSI_BYTES);
	return true;
}

static bool
ucsi_control(uint64_t command)
{
	struct ucsi_registers q = { .owner = UCSI_OWNER, .type = 1, .opcode = UCSI_WRITE };
	const uint32_t before = os_atomic_load(&ucsi.writes, acquire);

	memcpy(q.bytes + UCSI_AT_CONTROL, &command, sizeof(command));
	return glink_send(&glink.channel[CHANNEL_PMIC], &q, sizeof(q)) == 0 && moved(&ucsi.writes, before, 1000) && ucsi.result == 0;
}

/* One command, its answer (up to 16 bytes) and the receipt for it. The answer's length, or -1. */
static int
ucsi_command(uint64_t command, void *out, unsigned size)
{
	uint8_t r[UCSI_BYTES];
	uint32_t done = os_atomic_load(&ucsi.completes, acquire), cci = 0;

	if (!ucsi_control(command) || !moved(&ucsi.completes, done, 5000) || !ucsi_read(r)) {
		return -1;
	}
	memcpy(&cci, r + UCSI_AT_CCI, 4);
	done = os_atomic_load(&ucsi.completes, acquire);
	if ((command & 0xff) != UCSI_ACK_CC_CI && ucsi_control(UCSI_ACK_CC_CI | 1ull << 17)) {
		(void)moved(&ucsi.completes, done, 1000);
	}
	if (cci & (CCI_ERROR | CCI_NOT_SUPPORTED)) {
		return -1;
	}
	if (out != NULL) {
		bzero(out, size);
		memcpy(out, r + UCSI_AT_IN, size < CCI_LENGTH(cci) ? size : CCI_LENGTH(cci) < 16 ? CCI_LENGTH(cci) : 16);
	}
	return (int)CCI_LENGTH(cci);
}

static void
hex_line(const char *name, const uint8_t *bytes, unsigned length)
{
	char text[2 * 48 + 1];

	for (unsigned i = 0; i < length && i < 48; i++) {
		snprintf(text + 2 * i, 3, "%02x", bytes[i]);
	}
	text[2 * (length < 48 ? length : 48)] = 0;
	tell("adsp: port: %s %s\n", name, text);
}

/* What is at the port now: the connection, then what the other side offers and the cable. */
static void
port_look(void)
{
	struct zeta_port_state p = zeta_port;

	p.size = sizeof(p);
	p.good = ucsi_command(UCSI_GET_PORT_STATUS | UCSI_PORT, p.status, sizeof(p.status)) > 0;
	bzero(p.partner_source, sizeof(p.partner_source));
	bzero(p.partner_sink, sizeof(p.partner_sink));
	bzero(p.cable, sizeof(p.cable));
	if (p.good && (p.status[2] & 8)) {
		/* the partner's (bit 23) offers, four at a time from the offset (bits 24 to 31), as source (bit 34) or as sink */
		for (unsigned at = 0; at < 8; at += 4) {
			(void)ucsi_command(UCSI_GET_PDOS | UCSI_PORT | 1ull << 23 | (uint64_t)at << 24 | 3ull << 32 | 1ull << 34, &p.partner_source[at], 16);
		}
		(void)ucsi_command(UCSI_GET_PDOS | UCSI_PORT | 1ull << 23 | 3ull << 32, p.partner_sink, 16);
		(void)ucsi_command(UCSI_GET_CABLE | UCSI_PORT, p.cable, sizeof(p.cable));
	}
	memcpy(p.pan, ucsi.pan, sizeof(p.pan));
	p.changes = ucsi.changes;
	zeta_port = p;
	if (zeta_port_told != NULL) {
		zeta_port_told(&zeta_port);
	}
}

static void
port_tell(void)
{
	hex_line("registers' ability", zeta_port.ability, sizeof(zeta_port.ability));
	hex_line("connector's ability", zeta_port.port_ability, sizeof(zeta_port.port_ability));
	hex_line("connector", zeta_port.status, sizeof(zeta_port.status));
	hex_line("partner offers", (const uint8_t *)zeta_port.partner_source, sizeof(zeta_port.partner_source));
	hex_line("partner takes", (const uint8_t *)zeta_port.partner_sink, sizeof(zeta_port.partner_sink));
	hex_line("we offer", (const uint8_t *)zeta_port.own_source, sizeof(zeta_port.own_source));
	hex_line("we take", (const uint8_t *)zeta_port.own_sink, sizeof(zeta_port.own_sink));
	hex_line("cable", zeta_port.cable, sizeof(zeta_port.cable));
	hex_line("side", zeta_port.pan, sizeof(zeta_port.pan));
	tell("adsp: port: %u changes, %u notices, side told %u times (opcode %#x), last CCI %#x\n", ucsi.changes, ucsi.notices, ucsi.pan_notices,
	    ucsi.pan_opcode, ucsi.cci);
}

static bool
pan_say(uint32_t what, uint32_t port)
{
	const struct {
		uint32_t owner, type, opcode, words[2], reserved;
	} q = { PAN_OWNER, 1, PAN_WRITE, { what, port }, 0 };
	const uint32_t before = os_atomic_load(&ucsi.pan_answers, acquire);

	return glink_send(&glink.channel[CHANNEL_PMIC], &q, sizeof(q)) == 0 && moved(&ucsi.pan_answers, before, 1000);
}

static void
port_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t r[UCSI_BYTES];
	uint32_t pan_seen = 0, seen = 0;
	bool up = false;

	ucsi.runs = true;
	for (unsigned ms = 0; ms < 15000 && battmgr.wanted && !glink.channel[CHANNEL_PMIC].open; ms += 10) {
		sleep_ms(10);
	}
	if (battmgr.wanted && glink.channel[CHANNEL_PMIC].open) {
		up = ucsi_read(r) && ucsi_command(UCSI_SET_NOTICES | 0xdbe7ull << 16, NULL, 0) >= 0;
		if (up) {
			zeta_port.version = (uint32_t)r[0] | (uint32_t)r[1] << 8;
			(void)ucsi_command(UCSI_GET_CAPABILITY, zeta_port.ability, sizeof(zeta_port.ability));
			(void)ucsi_command(UCSI_GET_PORT_ABILITY | UCSI_PORT, zeta_port.port_ability, sizeof(zeta_port.port_ability));
			(void)ucsi_command(UCSI_GET_PDOS | UCSI_PORT | 3ull << 32 | 1ull << 34, zeta_port.own_source, 16);
			(void)ucsi_command(UCSI_GET_PDOS | UCSI_PORT | 3ull << 32, zeta_port.own_sink, 16);
		}
		if (pan_say(PAN_ENABLE, 0)) {
			(void)moved(&ucsi.pan_notices, 0, 500);
		}
		tell("adsp: port: UCSI %x.%x %s\n", zeta_port.version >> 8, zeta_port.version >> 4 & 15, up ? "answers" : "DOES NOT ANSWER");
		if (up) {
			port_look();
			port_tell();
		}
	}
	while (up && battmgr.wanted && glink.up && glink.channel[CHANNEL_PMIC].open) {
		const uint32_t changes = os_atomic_load(&ucsi.changes, acquire), pans = os_atomic_load(&ucsi.pan_notices, acquire);

		if (pans != pan_seen) {
			pan_seen = pans;
			/* the notice's first byte is the port's number, which the receipt repeats */
			(void)pan_say(PAN_ACK, ucsi.pan[0]);
			seen = changes - 1;
		}
		if (changes != seen) {
			seen = changes;
			port_look();
			(void)ucsi_command(UCSI_ACK_CC_CI | 1ull << 16, NULL, 0);
		}
		if (ucsi_asked != 0) {
			uint8_t answer[16];
			const uint64_t command = ucsi_asked;
			const int length = ucsi_command(command, answer, sizeof(answer));

			tell("adsp: port: command %#llx: %d bytes, CCI %#x\n", command, length, ucsi.cci);
			hex_line("answer", answer, sizeof(answer));
			ucsi_asked = 0;
		}
		sleep_ms(100);
	}
	ucsi.runs = false;
	thread_terminate(current_thread());
}

static void
port_start(void)
{
	thread_t thread;

	if (!ucsi.runs && kernel_thread_start(port_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
