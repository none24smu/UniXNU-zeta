/* Part of hakios.wifi_pcie.c: Linux shim locking and calling, QMI board/calibration/QDSS helpers, daemon startup (included in order). */


/* ---- what this first step stands in for ---------------------------------------------------------------
 * The OnePlus 9 port carries its own QRTR router inside its Wi-Fi driver, and the Linux shim its ath11k
 * object links against. This tree's QRTR is the ops interface the modem offers (sys/hakios.qrtr.h) and the
 * ath11k object is not linked in yet, so these say what they are instead of failing silently.
 */

/*
 * One lock for the whole LX runtime, taken by several threads as soon as the
 * radio comes up. It used to be made lazily on first use, where two threads
 * could each install their own lock and one would then unlock the other's.
 */
static LCK_GRP_DECLARE(pcie_lck_grp, "wifi-pcie");
static LCK_MTX_DECLARE(pcie_lock, &pcie_lck_grp);

void
lx_os_lock(void)
{
	lck_mtx_lock(&pcie_lock);
}

void
hakiospcie_lx_os_unlock(void)
{
	lck_mtx_unlock(&pcie_lock);
}

int
lx_os_sleep(const void *address, unsigned long long nanoseconds)
{
	uint64_t interval, deadline;

	nanoseconds_to_absolutetime(nanoseconds, &interval);
	clock_absolutetime_interval_to_deadline(interval, &deadline);
	return lck_mtx_sleep_deadline(&pcie_lock, LCK_SLEEP_DEFAULT, (event_t)address, THREAD_UNINT, deadline);
}

extern void loader_log_line(const char *line);

void
hakiospcie_tl(const char *format, ...)
{
	char line[480];
	va_list list;
	int n;

	va_start(list, format);
	n = vsnprintf(line + 11, sizeof(line) - 11, format, list);
	va_end(list);
	if (n < 0) {
		return;
	}
	memcpy(line, "wifi-pcie: ", 11);
	loader_log_line(line);
}



/*
 * The QMI helpers (sys/hakios.qmi.h) talk to the firmware through these four calls: a port of our own node of the
 * IPC router, datagrams to and from it, and the question "where is that service". The router's packets travel over
 * the IPCR channels stage 20 brought up (hakiospcie_qrtr_header in front of the payload), which is what this is.
 */
struct qrtr_lookup {
	uint32_t service, version, instance;
	struct qrtr_lookup *next;
};
struct qrtr_port {
	hakios_qrtr_receive_t receive;
	hakios_qrtr_server_t server;
	void *context;
	uint32_t id;                    /* our port number on this node */
	struct qrtr_lookup *lookups;    /* what this port asked to be told about */
	struct qrtr_port *next;
};

static struct qrtr_port *qrtr_ports;
static uint32_t qrtr_next_port = 0x4100;
static int (*qrtr_send_raw)(const void *, unsigned);

/* HAKIOS: QRTR hands the sender credit back with a RESUME_TX control packet.
 * The radio stops after a fixed number of frames, so try returning a credit for
 * every frame it sends us. */
static void
qrtr_grant(uint32_t node, uint32_t to_port, uint32_t from_port)
{
    uint8_t packet[sizeof(struct hakiospcie_qrtr_header) + sizeof(struct hakiospcie_qrtr_control)];
    struct hakiospcie_qrtr_header *head = (void *)packet;
    struct hakiospcie_qrtr_control *control = (void *)(packet + sizeof(*head));

    if (qrtr_send_raw == NULL) { return; }
    memset(packet, 0, sizeof(packet));
    head->version = 1;
    head->type = 7;                       /* QRTR_TYPE_RESUME_TX */
    head->source_node = 1;
    head->source_port = from_port;
    head->size = sizeof(*control);
    head->dest_node = node;
    head->dest_port = to_port;
    control->command = 7;
    control->words[0] = node;
    control->words[1] = to_port;
    qrtr_send_raw(packet, (unsigned)sizeof(packet));
}


static struct hakios_qrtr_port *
qrtr_open(hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context)
{
	struct qrtr_port *port = kalloc_type(struct qrtr_port, Z_WAITOK | Z_ZERO);

	if (port == NULL) {
		return NULL;
	}
	port->receive = receive;
	port->server = server;
	port->context = context;
	port->id = qrtr_next_port++;
	port->next = qrtr_ports;
	qrtr_ports = port;
	return (struct hakios_qrtr_port *)port;
}

/* HAKIOS: the board download carries file id 0xff on this machine because the
 * radio never told us a board id.  A real one is a small number, so rewrite it
 * to 0: 0xff may send the radio looking for a window that does not exist.
 */
static void
qmi_board_type_claim(uint8_t *data, unsigned length)
{
	unsigned i;

	if (wifi_board_type == 0 || length < 18) { return; }
	if (data[3] != 0x25 || data[4] != 0x00) { return; }
	for (i = 7; i + 4 <= length; i++) {
		if (data[i] == 0x15 && data[i + 1] == 0x01 && data[i + 2] == 0x00) {
			if (data[i + 3] != wifi_board_type) {
				hakiospcie_tl("QMI probe: the board data is claimed to be type %u, not %u\n",
				    wifi_board_type, data[i + 3]);
			}
			data[i + 3] = (uint8_t)wifi_board_type;
			return;
		}
	}
}

static void
qmi_board_file_id_zero(uint8_t *data, unsigned length)
{
	unsigned i;

	if (length < 18) { return; }
	if (data[3] != 0x25 || data[4] != 0x00) { return; }
	for (i = 7; i + 7 <= length; i++) {
		if (data[i] == 0x10 && data[i + 1] == 0x04 && data[i + 2] == 0x00) {
			if (data[i + 3] != 0 || data[i + 4] != 0) {
				hakiospcie_tl("QMI probe: the board data is asked for as file 0, not %02x\n", data[i + 3]);
			}
			data[i + 3] = 0; data[i + 4] = 0; data[i + 5] = 0; data[i + 6] = 0;
			return;
		}
	}
}

/* HAKIOS: the vendor's board download says nothing about the end of the file and
 * nothing about the bdf type: the radio works out the end from the byte count it
 * was given.  Our driver adds 0x14 (end) and 0x15 (bdf type) to every piece, and
 * the radio stops answering right after the piece that sets end=1.  Rebuild the
 * frame with only the TLVs the vendor sends.
 */
static unsigned
qmi_board_strip(uint8_t *data, unsigned length)
{
    unsigned in = 7;
    unsigned out = 7;

    while (in + 3 <= length) {
        unsigned len = (unsigned)data[in + 1] | ((unsigned)data[in + 2] << 8);
        unsigned whole = 3 + len;

        if (in + whole > length) { return length; }   /* not a clean walk: leave it */
        if (data[in] != 0x14 && data[in] != 0x15) {
            if (out != in) { memmove(data + out, data + in, whole); }
            out += whole;
        }
        in += whole;
    }
    if (in != length) { return length; }
    data[5] = (uint8_t)((out - 7) & 0xff);
    data[6] = (uint8_t)(((out - 7) >> 8) & 0xff);
    return out;
}

/* HAKIOS: one QMI request built by hand, straight onto the wire.  Used for the QDSS messages, which the
 * radio answers (or not) on its own; nothing waits for them. */
static void
qmi_probe_send(uint32_t node, uint32_t to_port, uint8_t transaction, uint8_t message,
    const uint8_t *body, unsigned body_length)
{
    uint8_t packet[64];
    struct hakiospcie_qrtr_header *head = (void *)packet;
    uint8_t *qmi = packet + sizeof(*head);
    unsigned total;

    if (qrtr_send_raw == NULL || body_length > sizeof(packet) - sizeof(*head) - 7) { return; }
    total = (unsigned)sizeof(*head) + 7 + body_length;
    memset(packet, 0, sizeof(packet));
    head->version = 1;
    head->type = 1;
    head->source_node = 1;
    head->source_port = 0x4100;
    head->size = (uint32_t)(7 + body_length);
    head->dest_node = node;
    head->dest_port = to_port;
    qmi[0] = 0x00;                              /* request */
    qmi[1] = (uint8_t)(transaction & 0xff);
    qmi[2] = (uint8_t)((transaction >> 8) & 0xff);
    qmi[3] = message;
    qmi[4] = (uint8_t)(body_length & 0xff);
    qmi[5] = (uint8_t)((body_length >> 8) & 0xff);
    qmi[6] = 0x00;
    if (body_length) { memcpy(qmi + 7, body, body_length); }
    qrtr_send_raw(packet, total);
}

/* HAKIOS: non-zero when the firmware's own trace (QDSS) is wanted.  It is the only place the firmware
 * says anything in its own words once its WMI never starts, so it is what a stage asks for when it
 * wants reasons: wifi_qdss=1 arms it before ath11k runs, wifi_qdss=2 also answers the firmware's own
 * request for trace memory (0x3f) if it makes one, wifi_qdss=3 does both. */
unsigned
hakios_qmi_qdss(void)
{
    return wifi_qdss;
}

/* HAKIOS: the memory the radio traces into.  It has to be memory the radio can write to, so an
 * allocation with a bus address of its own -- not a window of the pool: the pool is what the memory
 * exchange hands the firmware as its heap, and its tail is the firmware's to use as it likes. */
bool
hakios_qdss_memory(uint64_t *address, uint32_t *size)
{
    if (qdss_memory == 0 && (wifi_qdss & 16u)) {
        unsigned want = wifi_qdss_size;
        vm_offset_t kva;

        if (want < 0x10000u) { want = 0x10000u; }
        kva = radio_pool_kva();
        if (kva != 0 && radio_pool_iova != 0 && wifi_qdss_at >= radio_pool_iova &&
            (uint64_t)(wifi_qdss_at - radio_pool_iova) + want <= (uint64_t)radio_pool_size) {
            qdss_memory = kva + (wifi_qdss_at - radio_pool_iova);
            qdss_iova = wifi_qdss_at;
            qdss_bytes = want;
            memset((void *)qdss_memory, 0, want);
            dma_flush(qdss_memory, want);
            hakiospcie_tl("QMI probe: QDSS: %u bytes taken from the radio's own pool at %#llx "
                "(the window the radio can reach)\n", want, (unsigned long long)qdss_iova);
        } else {
            hakiospcie_tl("QMI probe: QDSS: %#x is not inside the radio's pool (base %#llx, %u bytes)\n",
                wifi_qdss_at, (unsigned long long)radio_pool_iova, radio_pool_size);
        }
    }
    if (qdss_memory == 0) {
        unsigned want = wifi_qdss_size;

        if (want < 0x10000u) { want = 0x10000u; }
        if (!dma_allocate(want, true, &qdss_memory, &qdss_iova)) {
            hakiospcie_tl("QMI probe: QDSS: no %u bytes of trace memory could be had\n", want);
            return false;
        }
        qdss_bytes = want;
        hakiospcie_tl("QMI probe: QDSS: %u bytes of trace memory of our own at %#llx (the old window "
            "was %#x, a piece of the pool)\n", want, (unsigned long long)qdss_iova, wifi_qdss_at);
    }
    if (address != NULL) { *address = qdss_iova; }
    if (size != NULL) { *size = qdss_bytes; }
    return true;
}

/* HAKIOS: the firmware's request for trace memory (QDSS 0x3f).  Its request names a size and a type
 * for each segment and never an address: the host is the one that knows where the memory is.  Said
 * out loud, because what it asks for is itself a word from the firmware, then answered. */
void
hakios_qdss_request(uint32_t node, uint32_t to_port, const uint8_t *body, unsigned length)
{
    unsigned at = 3, count = 0, tlv = 0;

    if (!wifi_qdss || body == NULL || length < 7) { return; }
    if (body[0] == 0x01) {                      /* TLV 1: the segments, with no _valid field */
        tlv = (unsigned)body[1] | ((unsigned)body[2] << 8);
        if (3 + tlv > length) { tlv = length - 3; }
        if (tlv >= 4) {
            count = (unsigned)body[at] | ((unsigned)body[at + 1] << 8) |
                ((unsigned)body[at + 2] << 16) | ((unsigned)body[at + 3] << 24);
            at += 4;
        }
        hakiospcie_tl("QMI probe: THE FIRMWARE ASKS FOR TRACE MEMORY (0x3f): %u segments\n", count);
        for (unsigned n = 0; n < count && n < 8 && at + 12 <= 3 + tlv; n++) {
            unsigned size = (unsigned)body[at] | ((unsigned)body[at + 1] << 8) |
                ((unsigned)body[at + 2] << 16) | ((unsigned)body[at + 3] << 24);
            unsigned type = (unsigned)body[at + 4] | ((unsigned)body[at + 5] << 8) |
                ((unsigned)body[at + 6] << 16) | ((unsigned)body[at + 7] << 24);
            unsigned cfg = (unsigned)body[at + 8] | ((unsigned)body[at + 9] << 8) |
                ((unsigned)body[at + 10] << 16) | ((unsigned)body[at + 11] << 24);
            hakiospcie_tl("QMI probe:   segment %u: type %u, %u bytes, %u configuration words\n",
                n, type, size, cfg);
            at += 12 + (cfg < 16 ? cfg * 8 : 0);
        }
    }
    qmi_qdss_ask(node, to_port);
}

/* HAKIOS: hand the radio a trace buffer, an empty configuration, and the order to start tracing. */
/* WLFW athdiag: read the firmware's own memory.  The request is one mandatory TLV holding
   offset, memory type (1 io, 2 ahb, 3 ddr) and length; the answer carries the bytes. */
static void
qmi_athdiag_read(uint32_t node, uint32_t to_port, uint32_t offset, uint32_t type, uint32_t length)
{
	uint8_t body[24];
	unsigned at = 0;
	static unsigned athdiag_asked;

	if (athdiag_asked) { return; }
	athdiag_asked = 1;
	body[at++] = 0x01; body[at++] = 12; body[at++] = 0x00;
	for (unsigned i = 0; i < 4; i++) { body[at++] = (uint8_t)((offset >> (8 * i)) & 0xff); }
	for (unsigned i = 0; i < 4; i++) { body[at++] = (uint8_t)((type >> (8 * i)) & 0xff); }
	for (unsigned i = 0; i < 4; i++) { body[at++] = (uint8_t)((length >> (8 * i)) & 0xff); }
	qmi_probe_send(node, to_port, 0x30, 0x30, body, at);
	hakiospcie_tl("QMI probe: athdiag read asked: %u bytes at %#x, memory type %u, node %u port %u\n",
	    length, offset, type, node, to_port);
}

static void
qmi_qdss_ask(uint32_t node, uint32_t to_port)
{
    uint8_t body[64];
    uint64_t address = 0;
    uint32_t size = 0;
    unsigned at = 0;

    if (qdss_asked || !wifi_qdss) { return; }
    if (!hakios_qdss_memory(&address, &size)) { return; }
    qdss_asked = 1;
    /* 0x40 qdss trace mem info: TLV 1 = a four-byte count, then 17-byte records of {address, size,
       type, restore}.  The firmware asked for a size; the address is the host's to name. */
    body[at++] = 0x01; body[at++] = 21; body[at++] = 0x00;
    body[at++] = 1; body[at++] = 0; body[at++] = 0; body[at++] = 0;          /* one segment */
    for (unsigned i = 0; i < 8; i++) { body[at++] = (uint8_t)((address >> (8 * i)) & 0xff); }
    for (unsigned i = 0; i < 4; i++) { body[at++] = (uint8_t)((size >> (8 * i)) & 0xff); }
    for (unsigned i = 0; i < 4; i++) { body[at++] = (uint8_t)((6u >> (8 * i)) & 0xff); }   /* type 6: QDSS */
    body[at++] = 0;                             /* restore: no */
    qmi_probe_send(node, to_port, 0x40, 0x40, body, at);
    hakiospcie_tl("QMI probe: QDSS memory offered: %#llx, %u bytes, to node %u port %u\n",
        (unsigned long long)address, size, node, to_port);

    /* 0x44 qdss trace config download: total size 0, segment 0, no data, end.  There is no
       configuration file here, so one segment that says it is the end: the firmware then traces with
       its own defaults, which is what a trace of "why did WMI not start" wants anyway. */
    at = 0;
    body[at++] = 0x01; body[at++] = 4; body[at++] = 0; body[at++] = 0; body[at++] = 0; body[at++] = 0; body[at++] = 0;
    body[at++] = 0x02; body[at++] = 4; body[at++] = 0; body[at++] = 0; body[at++] = 0; body[at++] = 0; body[at++] = 0;
    body[at++] = 0x03; body[at++] = 4; body[at++] = 0; body[at++] = 0; body[at++] = 0; body[at++] = 0; body[at++] = 0;
    body[at++] = 0x04; body[at++] = 1; body[at++] = 0; body[at++] = 1;
    qmi_probe_send(node, to_port, 0x41, 0x44, body, at);
    hakiospcie_tl("QMI probe: QDSS configuration sent empty, marked end\n");

    /* 0x45 qdss trace mode: on */
    at = 0;
    body[at++] = 0x01; body[at++] = 4; body[at++] = 0; body[at++] = 1; body[at++] = 0; body[at++] = 0; body[at++] = 0;
    qmi_probe_send(node, to_port, 0x42, 0x45, body, at);
    hakiospcie_tl("QMI probe: QDSS tracing asked to start\n");
}

/* HAKIOS: dump what the radio wrote into the trace buffer - count, first words, and any printable runs. */
static void
qmi_qdss_dump(void)
{
    unsigned words = 0, shown = 0;
    volatile const uint32_t *base;

    if (!wifi_qdss) { return; }
    if (qdss_memory == 0) {
        hakiospcie_tl("QMI probe: the trace buffer never reached the radio (nothing was asked)\n");
        return;
    }
    base = (volatile const uint32_t *)qdss_memory;
    dma_flush(qdss_memory, qdss_bytes);
    for (unsigned i = 0; i < qdss_bytes / 4; i++) { if (base[i]) { words++; } }
    hakiospcie_tl("QMI probe: the trace buffer at %#llx holds %u non-zero words of %u\n",
        (unsigned long long)qdss_iova, words, qdss_bytes / 4);
    for (unsigned i = 0; i < qdss_bytes / 4 && shown < 8; i += 4) {
        if (base[i] || base[i + 1] || base[i + 2] || base[i + 3]) {
            hakiospcie_tl("QMI probe: tracing %#llx: %08x %08x %08x %08x\n",
                (unsigned long long)qdss_iova + i * 4, base[i], base[i + 1], base[i + 2], base[i + 3]);
            shown++;
        }
    }
    /* printable runs, so a plain text log is readable without a decoder */
    {
        const char *text = (const char *)base;
        unsigned run = 0, at_start = 0, printed = 0;
        for (unsigned i = 0; i < qdss_bytes && printed < 12; i++) {
            char c = text[i];
            bool ok = (c >= 0x20 && c < 0x7f) || c == '\n' || c == '\r' || c == '\t';
            if (ok) {
                if (run == 0) { at_start = i; }
                run++;
            } else {
                if (run >= 8) {
                    hakiospcie_tl("QMI probe: trace text at %#llx: %.*s\n",
                        (unsigned long long)qdss_iova + at_start, run > 120 ? 120 : (int)run, text + at_start);
                    printed++;
                }
                run = 0;
            }
        }
        if (run >= 8 && printed < 12) {
            hakiospcie_tl("QMI probe: trace text at %#llx: %.*s\n",
                (unsigned long long)qdss_iova + at_start, run > 120 ? 120 : (int)run, text + at_start);
        }
    }
}

/* HAKIOS: list the TLVs of a QMI frame on one line, so the whole shape of a
 * long frame (the 575-byte wlan config, the 106-byte host cap) is visible in a
 * log line instead of the first twelve bytes. */
static void
qmi_tlv_report(const uint8_t *data, unsigned length, const char *what)
{
	char line[300];
	unsigned at = 7, used = 0;

	if (length < 7) { return; }
	for (unsigned i = 0; i < 40 && at + 3 <= length; i++) {
		unsigned len = (unsigned)data[at + 1] | ((unsigned)data[at + 2] << 8);
		int n = snprintf(line + used, sizeof(line) - used, "%02x:%u ",
		    data[at], len);
		if (n <= 0 || used + (unsigned)n >= sizeof(line)) { break; }
		used += (unsigned)n;
		at += 3 + len;
		if (at > length) { break; }
	}
	hakiospcie_tl("QMI probe: %s %u bytes: %s\n", what, length, line);
}

unsigned hakios_qmi_cal_file(void) { return (wifi_cal_file); }

bool
hakios_qmi_cal_download(void)
{
	/* HAKIOS: the phone's own second boot sends no calibration download at all
	 * (the trace carries only the three 0x22 frames and no 0x27), so this frame
	 * is ours alone.  It goes out a millisecond before the mission request and
	 * the mission is then never answered, so it is off by default and can be
	 * asked for with wifi_cal_download=1.  (hakios-nocaldl) */
	if (!wifi_cal_download) {
		return (false);
	}
	/* the vendor's calibration upload: valid, sizes zero, end */
	/* the IDL's own ids: 01 valid, 10 file_id, 11 total_size, 12 seg_id,
	 * 13 data (u16 count + bytes), 14 end */
	static const uint8_t cal[41] = {
		0x00, 0x01, 0x00, 0x27, 0x00, 0x22, 0x00,
		0x01, 0x01, 0x00, 0x01,
		0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x11, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x12, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x13, 0x02, 0x00, 0x00, 0x00,
		0x14, 0x01, 0x00, 0x01 };
	if (!ipcr.channels || !ipcr.service_port) {
		return (false);
	}
	return (ipcr_qrtr_send(1, 0x4000, ipcr.service_node, ipcr.service_port, cal, sizeof(cal)));
}

static bool
daemon_qmi_send(unsigned message, const void *body, unsigned body_length)
{
	uint8_t packet[64];
	struct hakiospcie_qrtr_header *head = (void *)packet;
	uint8_t *qmi = packet + sizeof(*head);
	struct qrtr_port *mine = (struct qrtr_port *)daemon_port;

	if (mine == NULL || !ipcr.channels || body_length > sizeof(packet) - sizeof(*head) - 7) {
		return false;
	}
	memset(packet, 0, sizeof(packet));
	head->version = 1;
	head->type = 1;
	head->source_node = 1;
	head->source_port = mine->id;
	head->size = 7 + body_length;
	head->dest_node = daemon_node;
	head->dest_port = daemon_peer;
	daemon_txn++;
	qmi[0] = 0;
	qmi[1] = (uint8_t)daemon_txn;
	qmi[2] = (uint8_t)(daemon_txn >> 8);
	qmi[3] = (uint8_t)message;
	qmi[4] = (uint8_t)(message >> 8);
	qmi[5] = (uint8_t)body_length;
	qmi[6] = (uint8_t)(body_length >> 8);
	if (body_length) { memcpy(qmi + 7, body, body_length); }
	hakiospcie_tl("QMI probe: daemon %#x txn %u leaves on port %#x\n", message, daemon_txn, mine->id);
	return ipcr_qrtr_send(1, mine->id, daemon_node, daemon_peer,
	    packet + sizeof(*head), 7 + body_length);
}

static void
daemon_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *qmi = data;
	unsigned message, result = 0xffu, error = 0xffu, at, declared;

	(void)context;
	if (length < 7 || node != daemon_node || port != daemon_peer) { return; }
	message = (unsigned)qmi[3] | ((unsigned)qmi[4] << 8);
	declared = (unsigned)qmi[5] | ((unsigned)qmi[6] << 8);
	if (declared + 7 != length) { return; }
	hakiospcie_tl("QMI probe: daemon in %#x type %u len %u stage %u bytes: "
	    "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
	    message, qmi[0], length, daemon_stage,
	    qmi[0], qmi[1], qmi[2], qmi[3], qmi[4], qmi[5], qmi[6],
	    length > 7 ? qmi[7] : 0, length > 8 ? qmi[8] : 0,
	    length > 9 ? qmi[9] : 0, length > 10 ? qmi[10] : 0,
	    length > 11 ? qmi[11] : 0, length > 12 ? qmi[12] : 0,
	    length > 13 ? qmi[13] : 0);
	if (qmi[0] == 4 && message == 0x37 && daemon_stage == 2) {
		daemon_stage = 3;
		hakiospcie_tl("QMI probe: daemon firmware memory ready; requesting capabilities\n");
		daemon_qmi_send(0x24, NULL, 0);
		return;
	}
	if (qmi[0] != 2) { return; }
	at = 7;
	while (at + 3 <= length) {
		unsigned type = qmi[at], tlv_length = (unsigned)qmi[at + 1] | ((unsigned)qmi[at + 2] << 8);
		at += 3;
		if (tlv_length > length - at) { return; }
		if (type == 2 && tlv_length == 4) {
			result = (unsigned)qmi[at] | ((unsigned)qmi[at + 1] << 8);
			error = (unsigned)qmi[at + 2] | ((unsigned)qmi[at + 3] << 8);
		}
		at += tlv_length;
	}
	if (at != length) { return; }
	hakiospcie_tl("QMI probe: daemon response %#x result %u error %u stage %u\n",
	    message, result, error, daemon_stage);
	if (daemon_stage == 1 && message == 0x20 && result == 0 && error == 0) {
		daemon_stage = 2;
		hakiospcie_tl("QMI probe: daemon registered; waiting for firmware memory ready\n");
	} else if (daemon_stage == 3 && message == 0x24 && result == 0 && error == 0) {
		static const uint8_t report[8] = { 0x01, 0x01, 0x00, 0x00, 0x11, 0x01, 0x00, 0x00 };

		daemon_stage = 4;
		daemon_qmi_send(0x26, report, sizeof(report));
	} else if (daemon_stage == 4 && message == 0x26 && result == 0 && error == 0) {
		daemon_stage = 5;
		hakiospcie_tl("QMI probe: daemon WLFW registration complete\n");
	}
}

static void
daemon_start(uint32_t node, uint32_t peer)
{
	static const uint8_t registration[23] = {
		0x10, 0x01, 0x00, 0x01,
		0x11, 0x01, 0x00, 0x01,
		0x12, 0x01, 0x00, 0x01,
		0x15, 0x04, 0x00, 0x4e, 0x4f, 0x4d, 0x44,
		0x17, 0x01, 0x00, 0x01
	};

	if (!wifi_daemon_client || !qmi_second_boot || daemon_port != NULL) { return; }
	daemon_port = qrtr_open(daemon_receive, NULL, NULL);
	if (daemon_port == NULL) {
		hakiospcie_tl("QMI probe: daemon port allocation failed\n");
		return;
	}
	daemon_node = node;
	daemon_peer = peer;
	daemon_stage = 1;
	daemon_txn = 0;
	if (!daemon_qmi_send(0x20, registration, sizeof(registration))) {
		hakiospcie_tl("QMI probe: daemon registration did not leave\n");
	}
}

