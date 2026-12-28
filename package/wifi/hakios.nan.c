/*
 * Wi-Fi Aware (neighbor awareness networking, "NAN"): nan0, and what iOS asks of it.
 *
 * iOS's wifip2pd makes the interface with VIRTUAL_IF_CREATE (94, role 9) on en0 once CARD_CAPABILITIES has bit 72, waits for a
 * service with the property IO80211VirtualInterfaceRole = "WiFi-Aware Discovery", and from then on sends its requests (268..332,
 * the NAN_* ones) as ioctls on nan0 and takes the events from the service's user client (hakios.wlan.cpp).
 *
 * On the other side is the radio's firmware, which keeps the cluster, sends the beacons and matches services by itself. It takes
 * messages: { u16 version 1 | id << 4, u16 length, u16 handle, u16 transaction }, then a fixed part for some, then settings of
 * { u16 type, u16 length, value }. The numbers are those of the Duo 2's own libwifi-hal-qcom.so (NanCommand::putNanEnable()).
 * Records' sizes: iOS 27's, from wifip2pd's own table of the C types it uses.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.input.h>
#include <sys/hakios.net.h>
#include <sys/hakios.sta.h>

#ifndef nitems
#define nitems(array) (sizeof(array) / sizeof((array)[0]))
#endif
extern int hakios_log(const char *format, ...) __printflike(1, 2);
#undef printf
#define printf hakios_log
extern void HakiosWLANStart(const char *interface, const uint8_t *address);
extern void HakiosNANEvent(uint32_t code, const void *data, unsigned length);
void lx_os_nan_heard(const void *message, unsigned length);

#define SIOCSA80211 0x802869c8u
#define SIOCGA80211 0xc02869c9u
struct apple80211req {
	char req_if_name[16];
	int32_t req_type;
	int32_t req_val;
	uint32_t req_len;
	user_addr_t req_data __attribute__((aligned(8)));
};

static LCK_GRP_DECLARE(nan_group, "hakios.nan");
static LCK_MTX_DECLARE(nan_lock, &nan_group);
static int nan_offer = 1;
SYSCTL_INT(_kern, OID_AUTO, zeta_nan, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &nan_offer, 0, "Wi-Fi Aware is offered to iOS");

static ifnet_t nan_ifp;
static struct ifnet_init_eparams nan_init;
static bool nan_init_set;
static uint8_t nan_address[6], nan_cluster[6];
static thread_call_t nan_attach_call;
static bool nan_wanted, nan_running;            /* what iOS asked for; what the firmware said */
static uint16_t nan_transaction;
static uint8_t nan_preference = 2;             /* how much the phone wants to lead a cluster (iOS: NAN_MASTER_PREFERENCE) */
static uint32_t value_get(int32_t type, void *data, uint32_t length);

bool
hakios_nan_offered(void)
{
	return nan_offer != 0;
}

bool
hakios_nan_is(ifnet_t ifp)
{
	return ifp != NULL && ifp == nan_ifp;
}

/* ---- the firmware's messages ---- */

enum {
	NAN_CONFIGURATION_REQ = 1, NAN_PUBLISH_REQ = 3, NAN_PUBLISH_CANCEL_REQ = 5, NAN_PUBLISH_TERMINATED_IND = 8,
	NAN_SUBSCRIBE_REQ = 9, NAN_SUBSCRIBE_CANCEL_REQ = 11, NAN_MATCH_IND = 13, NAN_MATCH_EXPIRED_IND = 14,
	NAN_SUBSCRIBE_TERMINATED_IND = 15, NAN_DE_EVENT_IND = 16, NAN_FOLLOWUP_REQ = 17, NAN_FOLLOWUP_RSP = 18, NAN_FOLLOWUP_IND = 19,
	NAN_ENABLE_REQ = 22, NAN_DISABLE_REQ = 24, NAN_DISABLE_IND = 26, NAN_BEACON_SDF_REQ = 30, NAN_CAPABILITIES_REQ = 33,
	NAN_SELF_TRANSMIT_FOLLOWUP_IND = 35,
};
enum {                                          /* settings that go with a service... */
	SET_SERVICE_NAME = 0, SET_MATCH_FILTER = 1, SET_TX_FILTER = 2, SET_RX_FILTER = 3, SET_SERVICE_INFO = 4, SET_VENDOR = 6,
	SET_SDEA_CONTROL = 0x15, SET_EXTENDED_INFO = 0x1c, SET_WINDOWS_2G = 0xd, SET_WINDOWS_5G = 0xe,
	/* ...and with the radio */
	SET_5G = 0x1006, SET_MASTER_PREFERENCE = 0x100e, SET_CLUSTER_LOW = 0x100f, SET_CLUSTER_HIGH = 0x1010, SET_SOURCE_MAC = 0x1013,
	SET_BEACON_INTERVAL = 0x1021,           /* ms (the stock Wi-Fi service's discoveryBeaconIntervalMs) */
	SET_PEER_MAC = 0x2002,
	HEARD_OWN_ADDRESS = 0x3000, HEARD_CLUSTER_STARTED = 0x3001, HEARD_CLUSTER_JOINED = 0x3002,
};
enum {                                          /* events for iOS (APPLE80211_M_NAN_*) */
	EVENT_ROLE = 95, EVENT_MASTER = 96, EVENT_CLUSTER = 97, EVENT_FOLLOW_UP_SENT = 99, EVENT_DISCOVERY = 100,
	EVENT_PUBLISH_TERMINATED = 104, EVENT_SUBSCRIBE_TERMINATED = 105, EVENT_FOLLOW_UP = 106,
};

#define NAN_MESSAGE_MOST 1532                   /* the stock driver's limit */
struct nan_message {
	unsigned length;
	uint8_t bytes[NAN_MESSAGE_MOST];
};

/* what iOS publishes and looks for: its number for it, and the firmware's */
struct nan_service {
	bool used, known, publish;
	uint8_t id;                             /* iOS's */
	uint8_t hash[6];
	uint16_t handle, transaction;           /* the firmware's; the message that asked for it */
};
static struct nan_service nan_services[16];

/* somebody found: the firmware names them by a number, iOS by address and their number of the service */
struct nan_peer {
	uint32_t match;
	uint16_t handle;
	uint8_t mac[6], instance;
};
static struct nan_peer nan_peers[32];
static unsigned nan_peers_next;

struct nan_sent {                               /* a message to a peer that is on its way */
	uint16_t transaction, token;
	uint8_t id, instance, mac[6];
};
static struct nan_sent nan_follow_ups[8];
static unsigned nan_follow_ups_next;

static LCK_MTX_DECLARE(nan_ask_lock, &nan_group);       /* one question to the firmware at a time */
static uint16_t nan_waited, nan_answer_status, nan_answer_value;
static bool nan_answered;
static uint32_t nan_capability[24];             /* the firmware's own list, as it came */
static bool nan_capability_known;
static uint8_t nan_role, nan_sync;              /* 1 anchor master, 2 master, 3 none of these; 1 in step, 2 not */

static uint16_t
get16(const void *at)
{
	uint16_t value;

	memcpy(&value, at, sizeof(value));
	return value;
}

static struct nan_message *
message_new(unsigned id, uint16_t handle)
{
	struct nan_message *m = kalloc_data(sizeof(*m), Z_WAITOK | Z_ZERO);
	uint16_t head[4] = { (uint16_t)(1 | id << 4), 0, handle, 0 };

	if (m != NULL) {
		memcpy(m->bytes, head, sizeof(head));
		m->length = sizeof(head);
	}
	return m;
}

static void
message_put(struct nan_message *m, const void *value, unsigned length)
{
	if (m->length + length > sizeof(m->bytes)) {
		m->length = sizeof(m->bytes) + 1;       /* too long: ask() refuses it */
		return;
	}
	memcpy(m->bytes + m->length, value, length);
	m->length += length;
}

static void
message_set(struct nan_message *m, uint16_t type, const void *value, uint16_t length)
{
	uint16_t head[2] = { type, length };

	if (m->length <= sizeof(m->bytes)) {
		message_put(m, head, sizeof(head));
	}
	if (m->length <= sizeof(m->bytes)) {
		message_put(m, value, length);
	}
}

static uint16_t
message_number(struct nan_message *m)
{
	uint16_t number;

	lck_mtx_lock(&nan_lock);
	if (++nan_transaction == 0) {
		nan_transaction = 1;
	}
	number = nan_transaction;
	lck_mtx_unlock(&nan_lock);
	memcpy(m->bytes + 6, &number, sizeof(number));
	return number;
}

/* Sends the message and frees it. */
static int
message_send(struct nan_message *m)
{
	uint16_t length = (uint16_t)m->length;
	int error;

	if (m->length > sizeof(m->bytes)) {
		error = E2BIG;
	} else {
		memcpy(m->bytes + 2, &length, sizeof(length));
		error = hakios_sta_ask_nan(m->bytes, m->length);
	}
	kfree_data(m, sizeof(*m));
	return error;
}

/* Sends the message (which has its number) and waits for the firmware's answer to it. */
static int
message_ask(struct nan_message *m, uint16_t number, const char *what)
{
	struct timespec limit = { 2, 0 };
	int error;

	lck_mtx_lock(&nan_ask_lock);
	lck_mtx_lock(&nan_lock);
	nan_waited = number;
	nan_answered = false;
	lck_mtx_unlock(&nan_lock);
	error = message_send(m);
	lck_mtx_lock(&nan_lock);
	while (error == 0 && !nan_answered) {
		error = msleep(&nan_answered, &nan_lock, PWAIT, "hakios_nan", &limit);
	}
	if (error == EWOULDBLOCK) {
		error = ETIMEDOUT;
	}
	nan_waited = 0;
	if (error == 0 && nan_answer_status != 0) {
		error = EIO;
	}
	uint16_t status = nan_answer_status, value = nan_answer_value;
	lck_mtx_unlock(&nan_lock);
	lck_mtx_unlock(&nan_ask_lock);
	if (error != 0) {
		printf("nan: %s: %d (the firmware's status %u, value %u)\n", what, error, status, value);
	}
	return error;
}

static void
hex(const char *what, const void *data, unsigned length)
{
	char line[3 * 32 + 1];
	const uint8_t *byte = data;

	for (unsigned at = 0; at < length && at < 256; at += 32) {
		unsigned n = 0;
		for (unsigned i = at; i < length && i < at + 32; i++) {
			n += snprintf(line + n, sizeof(line) - n, "%02x ", byte[i]);
		}
		printf("nan: %s %3u: %s\n", what, at, line);
	}
}

/* The station's thread has sent it, or not. */
void
hakios_nan_sent(const void *message, unsigned length, int error)
{
	if (error != 0) {
		printf("nan: message %u (%u bytes) did not reach the firmware: %d\n", length >= 2 ? get16(message) >> 4 : 0, length, error);
	}
}

struct nan_device_info {                        /* 280, as AppleBCMWLANNANInterface::copyDeviceInfo() fills it */
	uint8_t enabled, unused_0[6], merging;
	uint8_t role, sync, hop_count, unused_1[2];
	uint8_t cluster[6];
	uint8_t anchor[6], anchor_preference, anchor_random;
	uint8_t master[6], preference, random;
	uint8_t unused_2;
	uint32_t counters[3];
} __attribute__((packed));
static_assert(sizeof(struct nan_device_info) == 48);

static void
device_info(struct nan_device_info *info)
{
	memset(info, 0, sizeof(*info));
	lck_mtx_lock(&nan_lock);
	info->enabled = nan_running;
	info->role = nan_role;
	info->sync = nan_sync;
	memcpy(info->cluster, nan_cluster, 6);
	if (nan_role == 1) {
		memcpy(info->anchor, nan_address, 6);
		memcpy(info->master, nan_address, 6);
		info->anchor_preference = info->preference = nan_preference;
	}
	lck_mtx_unlock(&nan_lock);
}

/* The firmware began a cluster of its own, or joined one: iOS hears of the cluster, of this phone's part in it and of the master. */
static void
cluster_changed(const uint8_t *cluster, bool started)
{
	struct {
		uint32_t role, sync;
		uint8_t reason, unused[3];
	} part = { started ? 1 : 3, 1, 0, { 0 } };
	struct {
		struct nan_device_info info;
		uint32_t what;
	} master = { .what = 3 };               /* the master and its cluster are other ones */
	static_assert(sizeof(part) == 12 && sizeof(master) == 52);

	lck_mtx_lock(&nan_lock);
	memcpy(nan_cluster, cluster, 6);
	nan_role = (uint8_t)part.role;
	nan_sync = 1;
	lck_mtx_unlock(&nan_lock);
	printf("nan: the phone %s a cluster\n", started ? "began" : "joined");
	device_info(&master.info);
	HakiosNANEvent(EVENT_CLUSTER, cluster, 6);
	HakiosNANEvent(EVENT_ROLE, &part, sizeof(part));
	HakiosNANEvent(EVENT_MASTER, &master, sizeof(master));
}

/* What was found or received, as iOS takes it: a short head, and then the attributes of the frame. */
struct nan_heard {
	uint8_t id, instance;                   /* iOS's number for its service; the peer's for theirs */
	uint8_t mac[6];
	int8_t rssi;
	uint8_t unused[3];
	uint32_t channel_version, channel, channel_flags;
	uint16_t length;                        /* of the attributes, that follow at 26 */
	uint8_t attributes[];
} __attribute__((packed));
static_assert(sizeof(struct nan_heard) == 26);

#define HEARD_ROOM 2304

static unsigned
attribute_put(uint8_t *to, unsigned at, const void *data, unsigned length)
{
	if (at + length > HEARD_ROOM) {
		return at;
	}
	memcpy(to + at, data, length);
	return at + length;
}

/*
 * The firmware hands over the pieces of a frame, iOS wants the attributes of the frame: the service descriptor (3) and, when there
 * is something in it, its extension (14), put together again as the specification has them.
 */
static void
service_heard(unsigned event, uint8_t kind, uint16_t handle, uint32_t match, const uint8_t *settings, unsigned length)
{
	struct nan_heard *heard = kalloc_data(sizeof(*heard) + HEARD_ROOM, Z_WAITOK | Z_ZERO);
	const uint8_t *info = NULL, *filter = NULL, *extended = NULL;
	unsigned info_length = 0, filter_length = 0, extended_length = 0, at = 0;
	uint32_t control = 0;
	bool found = false, has_control = false;
	uint8_t hash[6];
	uint16_t size;

	if (heard == NULL) {
		return;
	}
	heard->channel_version = 1;
	heard->channel = 6;                     /* discovery windows are on channel 6 (2.4 GHz, 20 MHz) */
	heard->channel_flags = 0xa;
	heard->rssi = -60;                      /* until a setting says better */
	for (unsigned i = 0; i + 4 <= length;) {
		const uint16_t type = get16(settings + i), n = get16(settings + i + 2);
		const uint8_t *value = settings + i + 4;

		if (i + 4 + n > length) {
			break;
		}
		switch (type) {
		case SET_PEER_MAC:
			memcpy(heard->mac, value, MIN(n, 6));
			break;
		case SET_SERVICE_INFO:
			info = value;
			info_length = n;
			break;
		case SET_MATCH_FILTER:
			filter = value;
			filter_length = n;
			break;
		case SET_EXTENDED_INFO:
			extended = value;
			extended_length = n;
			break;
		case SET_SDEA_CONTROL:
			memcpy(&control, value, MIN(n, 4));
			has_control = true;
			break;
		default:
			printf("nan: heard with setting %#x (%u bytes)\n", type, n);
		}
		i += 4 + n;
	}
	heard->instance = (uint8_t)match;
	lck_mtx_lock(&nan_lock);
	for (unsigned i = 0; i < nitems(nan_services); i++) {
		if (nan_services[i].used && nan_services[i].known && nan_services[i].handle == handle) {
			heard->id = nan_services[i].id;
			memcpy(hash, nan_services[i].hash, 6);
			found = true;
		}
	}
	if (found) {
		struct nan_peer *peer = NULL;

		for (unsigned i = 0; i < nitems(nan_peers); i++) {
			if (nan_peers[i].handle == handle && nan_peers[i].match == match) {
				peer = &nan_peers[i];
			}
		}
		if (peer == NULL) {
			peer = &nan_peers[nan_peers_next++ % nitems(nan_peers)];
		}
		peer->handle = handle;
		peer->match = match;
		peer->instance = heard->instance;
		memcpy(peer->mac, heard->mac, 6);
	}
	lck_mtx_unlock(&nan_lock);
	if (!found) {
		printf("nan: something was heard for service %u, which iOS does not have\n", handle);
		kfree_data(heard, sizeof(*heard) + HEARD_ROOM);
		return;
	}
	{
		const uint8_t info_size = (uint8_t)info_length, filter_size = (uint8_t)filter_length;
		const uint8_t about[3] = { heard->instance, heard->id, (uint8_t)(kind | (filter_length ? 4 : 0) | (info_length ? 16 : 0)) };
		const uint8_t id = 3;

		info_length = info_size;
		filter_length = filter_size;
		size = (uint16_t)(6 + 3 + (filter_length ? 1 + filter_length : 0) + (info_length ? 1 + info_length : 0));
		at = attribute_put(heard->attributes, at, &id, 1);
		at = attribute_put(heard->attributes, at, &size, 2);
		at = attribute_put(heard->attributes, at, hash, 6);
		at = attribute_put(heard->attributes, at, about, 3);
		if (filter_length) {
			at = attribute_put(heard->attributes, at, &filter_size, 1);
			at = attribute_put(heard->attributes, at, filter, filter_length);
		}
		if (info_length) {
			at = attribute_put(heard->attributes, at, &info_size, 1);
			at = attribute_put(heard->attributes, at, info, info_length);
		}
	}
	if (has_control || extended_length != 0) {
		const uint8_t id = 14;
		const uint16_t flags = (uint16_t)(control & ~0x300u);    /* (no range limit and no update number go with it) */
		const uint16_t extended_size = (uint16_t)extended_length;

		size = (uint16_t)(3 + (extended_length ? 2 + extended_length : 0));
		at = attribute_put(heard->attributes, at, &id, 1);
		at = attribute_put(heard->attributes, at, &size, 2);
		at = attribute_put(heard->attributes, at, &heard->instance, 1);
		at = attribute_put(heard->attributes, at, &flags, 2);
		if (extended_length) {
			at = attribute_put(heard->attributes, at, &extended_size, 2);
			at = attribute_put(heard->attributes, at, extended, extended_length);
		}
	}
	heard->length = (uint16_t)at;
	HakiosNANEvent(event, heard, (unsigned)sizeof(*heard) + at);
	kfree_data(heard, sizeof(*heard) + HEARD_ROOM);
}

static void
service_ended(uint16_t handle, uint32_t reason)
{
	uint8_t said[2] = { 0, (uint8_t)(reason == 0 ? 2 : 1) };        /* by request; or its time is over */
	bool found = false, publish = false;

	lck_mtx_lock(&nan_lock);
	for (unsigned i = 0; i < nitems(nan_services); i++) {
		if (nan_services[i].used && nan_services[i].known && nan_services[i].handle == handle) {
			said[0] = nan_services[i].id;
			publish = nan_services[i].publish;
			nan_services[i].used = false;
			found = true;
		}
	}
	lck_mtx_unlock(&nan_lock);
	if (found) {
		HakiosNANEvent(publish ? EVENT_PUBLISH_TERMINATED : EVENT_SUBSCRIBE_TERMINATED, said, sizeof(said));
	}
}

static void
follow_up_sent(uint16_t transaction, bool good)
{
	struct {
		uint8_t id, instance, unused[2];
		uint32_t token, status;
		uint8_t mac[6], unused_1[2];
	} said = { .status = !good };
	static_assert(sizeof(said) == 20);
	bool found = false;

	lck_mtx_lock(&nan_lock);
	for (unsigned i = 0; i < nitems(nan_follow_ups); i++) {
		struct nan_sent *sent = &nan_follow_ups[i];

		if (sent->transaction == transaction && transaction != 0) {
			said.id = sent->id;
			said.instance = sent->instance;
			said.token = sent->token;
			memcpy(said.mac, sent->mac, 6);
			sent->transaction = 0;
			found = true;
		}
	}
	lck_mtx_unlock(&nan_lock);
	if (found) {
		HakiosNANEvent(EVENT_FOLLOW_UP_SENT, &said, sizeof(said));
	}
}

/* On the radio's receiving thread. */
void
lx_os_nan_heard(const void *message, unsigned length)
{
	const uint8_t *bytes = message;
	unsigned id;
	uint16_t handle, transaction, status = 0, value = 0;
	uint32_t word = 0;

	if (length < 8) {
		return;
	}
	id = get16(bytes) >> 4;
	handle = get16(bytes + 4);
	transaction = get16(bytes + 6);
	if (length >= 12) {
		status = get16(bytes + 8);
		value = get16(bytes + 10);
		memcpy(&word, bytes + 8, 4);
	}
	printf("nan: the firmware says %u (%u bytes), service %u, message %u, status %u, value %u\n", id, length, handle, transaction,
	    status, value);
	if (id == NAN_MATCH_IND || id == NAN_FOLLOWUP_IND) {
		hex("heard", message, length);
	}

	switch (id) {
	case NAN_DE_EVENT_IND:
		for (unsigned i = 8; i + 4 <= length; i += 4 + get16(bytes + i + 2)) {
			const uint16_t type = get16(bytes + i), n = get16(bytes + i + 2);

			if (i + 4 + n <= length && n >= 6 && (type == HEARD_CLUSTER_STARTED || type == HEARD_CLUSTER_JOINED)) {
				cluster_changed(bytes + i + 4, type == HEARD_CLUSTER_STARTED);
			}
		}
		return;
	case NAN_MATCH_IND:                     /* { match, flags }, settings */
		if (length >= 16) {
			service_heard(EVENT_DISCOVERY, 0, handle, word, bytes + 16, length - 16);
		}
		return;
	case NAN_FOLLOWUP_IND:
		if (length >= 16) {
			service_heard(EVENT_FOLLOW_UP, 2, handle, word, bytes + 16, length - 16);
		}
		return;
	case NAN_PUBLISH_TERMINATED_IND:
	case NAN_SUBSCRIBE_TERMINATED_IND:
		service_ended(handle, word);
		return;
	case NAN_SELF_TRANSMIT_FOLLOWUP_IND:
		follow_up_sent(transaction, word == 0);
		return;
	case NAN_DISABLE_IND:
		lck_mtx_lock(&nan_lock);
		nan_running = false;
		nan_role = nan_sync = 0;
		memset(nan_services, 0, sizeof(nan_services));
		memset(nan_peers, 0, sizeof(nan_peers));
		lck_mtx_unlock(&nan_lock);
		return;
	case NAN_FOLLOWUP_RSP:
		if (status != 0) {
			follow_up_sent(transaction, false);
		}
		break;
	case NAN_CAPABILITIES_REQ + 1:
		if (status == 0 && length > 16) {
			lck_mtx_lock(&nan_lock);
			memcpy(nan_capability, bytes + 16, MIN(sizeof(nan_capability), length - 16));
			nan_capability_known = true;
			lck_mtx_unlock(&nan_lock);
		}
		break;
	default:
		break;
	}
	/* an answer: somebody may wait for it */
	lck_mtx_lock(&nan_lock);
	if (id == NAN_PUBLISH_REQ + 1 || id == NAN_SUBSCRIBE_REQ + 1) {
		for (unsigned i = 0; i < nitems(nan_services); i++) {
			if (nan_services[i].used && !nan_services[i].known && nan_services[i].transaction == transaction) {
				nan_services[i].handle = handle;
				nan_services[i].known = status == 0;
				nan_services[i].used = status == 0;
			}
		}
	}
	if (transaction != 0 && transaction == nan_waited) {
		nan_answer_status = status;
		nan_answer_value = value;
		nan_answered = true;
		wakeup(&nan_answered);
	}
	lck_mtx_unlock(&nan_lock);
}

/* ---- what iOS asks for, as the firmware's messages ---- */

static int
simple(unsigned id, uint16_t handle, const char *what)
{
	struct nan_message *m = message_new(id, handle);

	return m == NULL ? ENOMEM : message_ask(m, message_number(m), what);
}

/*
 * What iOS wants in every frame (NAN_VENDOR_PAYLOAD: { u32 length, attributes }). The firmware writes the attributes of the
 * specification itself; of iOS's own it takes the vendor's (221: { u16 length, OUI, bytes }).
 */
static void
vendor_payload(const uint8_t *record, uint32_t length)
{
	uint32_t used;

	if (length < 8) {
		return;
	}
	memcpy(&used, record, 4);
	used = MIN(used, length - 4);
	for (uint32_t i = 4; i + 3 <= 4 + used; i += 3 + get16(record + i + 1)) {
		const uint16_t n = get16(record + i + 1);

		if (record[i] == 221 && n > 3 && i + 3 + n <= 4 + used) {
			struct nan_message *m = message_new(NAN_BEACON_SDF_REQ, 0);
			uint8_t value[256] = { 0xf };   /* sent, in discovery beacons, sync beacons and service frames */

			if (m == NULL) {
				return;
			}
			memcpy(value + 1, record + i + 3, MIN(n, sizeof(value) - 1));
			message_set(m, SET_VENDOR, value, (uint16_t)(1 + MIN(n, sizeof(value) - 1)));
			(void)message_ask(m, message_number(m), "the vendor's attribute");
		}
	}
}

static uint32_t nan_beacons;                    /* discovery beacons, every so many ms (0: as the firmware likes) */
static uint32_t nan_windows[2];                 /* awake in discovery windows, as the standard counts: 0 none, 1 each, 2 every 2nd, 3 every 4th, 4, 5; 2.4 and 5 GHz */

static int
nan_enable(bool on)
{
	struct nan_message *m;
	int error;

	nan_wanted = on;
	if (!on) {
		return nan_running ? simple(NAN_DISABLE_REQ, 0, "off") : 0;
	}
	if (nan_running) {
		return 0;
	}
	m = message_new(NAN_ENABLE_REQ, 0);
	if (m == NULL) {
		return ENOMEM;
	}
	{
		/* any cluster of the range 50:6f:9a:01:xx:xx; and the address iOS chose for the interface */
		const uint16_t low = 0, high = 0xffff;
		const uint8_t yes = 1;

		message_set(m, SET_CLUSTER_LOW, &low, sizeof(low));
		message_set(m, SET_CLUSTER_HIGH, &high, sizeof(high));
		message_set(m, SET_MASTER_PREFERENCE, &nan_preference, sizeof(nan_preference));
		message_set(m, SET_5G, &yes, sizeof(yes));
		message_set(m, SET_SOURCE_MAC, nan_address, sizeof(nan_address));
		if (nan_beacons != 0) {
			message_set(m, SET_BEACON_INTERVAL, &nan_beacons, sizeof(nan_beacons));
		}
		if (nan_windows[0] != 0) {
			message_set(m, SET_WINDOWS_2G, &nan_windows[0], sizeof(nan_windows[0]));
			message_set(m, SET_WINDOWS_5G, &nan_windows[1], sizeof(nan_windows[1]));
		}
	}
	error = message_ask(m, message_number(m), "on");
	if (error == 0) {
		uint8_t payload[264];
		uint32_t length;

		lck_mtx_lock(&nan_lock);
		nan_running = true;
		lck_mtx_unlock(&nan_lock);
		length = value_get(330, payload, sizeof(payload));
		vendor_payload(payload, length);
	}
	return error;
}

/* A setting of the radio's while it runs. */
static int
nan_configure(uint16_t type, const void *value, uint16_t length)
{
	struct nan_message *m;

	if (!nan_running) {
		return 0;                       /* it goes with the message that switches it on */
	}
	m = message_new(NAN_CONFIGURATION_REQ, 0);
	if (m == NULL) {
		return ENOMEM;
	}
	message_set(m, type, value, length);
	return message_ask(m, message_number(m), "a setting");
}

/* apple80211_nan_publish_data and apple80211_nan_subscribe_data begin the same way */
struct nan_filter {
	uint8_t bytes[32];
	uint16_t length;
};
struct nan_service_name {
	uint8_t bytes[256];
	uint16_t length;
};
struct nan_ask {
	uint8_t hash[6];
	struct nan_service_name name;
	struct nan_filter tx[16], rx[16];       /* 0x108, 0x328 */
	uint8_t info[2048];                     /* 0x548 */
	uint16_t info_length;                   /* 0xd48 */
};
static_assert(offsetof(struct nan_ask, tx) == 0x108 && offsetof(struct nan_ask, rx) == 0x328 &&
    offsetof(struct nan_ask, info) == 0x548 && offsetof(struct nan_ask, info_length) == 0xd48);

static uint32_t
get32(const void *at)
{
	uint32_t value;

	memcpy(&value, at, sizeof(value));
	return value;
}

/* A list of { length, bytes }, as the frames carry it. */
static void
filters(struct nan_message *m, uint16_t type, const struct nan_filter *filter, unsigned count)
{
	uint8_t list[256];
	unsigned at = 0;

	for (unsigned i = 0; i < MIN(count, 16); i++) {
		const unsigned n = MIN(filter[i].length, 32);

		if (at + 1 + n > 255) {
			break;
		}
		list[at++] = (uint8_t)n;
		memcpy(list + at, filter[i].bytes, n);
		at += n;
	}
	if (at != 0) {
		message_set(m, type, list, (uint16_t)at);
	}
}

static int
service_start(const uint8_t *record, uint32_t length, bool publish)
{
	const struct nan_ask *ask = (const void *)record;
	const uint8_t id = record[publish ? 0xd4f : 0xdaf];
	const uint16_t control = get16(record + (publish ? 0xd68 : 0xe0c));
	struct nan_service *service = NULL;
	struct nan_message *m;
	uint16_t number, handle = 0xffff;       /* (a new one) */
	bool again = false;
	int error;

	if (length < (publish ? 5576u : 3604u)) {
		return EINVAL;
	}
	if (!nan_running) {
		return ENETDOWN;
	}
	lck_mtx_lock(&nan_lock);                /* the same number once more: the service says something else from now on */
	for (unsigned i = 0; i < nitems(nan_services) && !again; i++) {
		if (nan_services[i].used && nan_services[i].known && nan_services[i].publish == publish && nan_services[i].id == id) {
			service = &nan_services[i];
			handle = service->handle;
			again = true;
		}
	}
	lck_mtx_unlock(&nan_lock);
	m = message_new(publish ? NAN_PUBLISH_REQ : NAN_SUBSCRIBE_REQ, handle);
	if (m == NULL) {
		return ENOMEM;
	}
	{
		const uint32_t ttl = get32(record + (publish ? 0xd5c : 0xe04)), period = get32(record + (publish ? 0xd58 : 0xe00));
		/* iOS: ~0 for "until it is ended"; the firmware: 0. Periods of 1 are "every discovery window" */
		const uint16_t times[2] = { ttl > 0xfffe ? 0 : (uint16_t)ttl, period == 0 || period > 16 ? 1 : (uint16_t)period };
		uint32_t flags;

		if (publish) {
			const uint8_t kinds = record[0xd4d];            /* 1: on its own; 2: when asked */

			flags = 1u |                                    /* (no word when somebody was answered) */
			    (uint32_t)((kinds & 3) == 3 ? 2 : (kinds & 2) ? 1 : 0) << 1 |
			    (uint32_t)(record[0xd4e] != 1) << 3;        /* answers go to the one who asked, or to all */
		} else {
			flags = (record[0xdae] >> 1 & 1) |              /* asks, or only listens */
			    1u << 5;                                    /* a peer is reported again only when what it says changes */
		}
		message_put(m, times, sizeof(times));
		message_put(m, &flags, sizeof(flags));
	}
	if (ask->name.length != 0 && ask->name.length < 256) {
		message_set(m, SET_SERVICE_NAME, ask->name.bytes, ask->name.length);
	}
	if (ask->info_length != 0) {
		message_set(m, SET_SERVICE_INFO, ask->info, MIN(ask->info_length, 255));
	}
	filters(m, SET_RX_FILTER, ask->rx, record[publish ? 0xd4b : 0xdac]);
	filters(m, SET_TX_FILTER, ask->tx, record[publish ? 0xd4a : 0xdab]);
	if (control != 0) {
		const uint32_t wide = control;

		message_set(m, SET_SDEA_CONTROL, &wide, sizeof(wide));
	}
	if (publish && get16(record + 0x15ae) != 0) {
		message_set(m, SET_EXTENDED_INFO, record + 0xdae, MIN(get16(record + 0x15ae), 1024));
	}

	number = message_number(m);
	lck_mtx_lock(&nan_lock);
	for (unsigned i = 0; i < nitems(nan_services) && service == NULL; i++) {
		if (!nan_services[i].used) {
			service = &nan_services[i];
		}
	}
	if (again) {
		service->transaction = number;
	} else if (service != NULL) {
		*service = (struct nan_service){ .used = true, .publish = publish, .id = id, .transaction = number };
		memcpy(service->hash, ask->hash, 6);
	}
	lck_mtx_unlock(&nan_lock);
	if (service == NULL) {
		kfree_data(m, sizeof(*m));
		return ENOSPC;
	}
	error = message_ask(m, number, publish ? "a service to publish" : "a service to look for");
	if (error != 0 && !again) {
		lck_mtx_lock(&nan_lock);
		service->used = false;
		lck_mtx_unlock(&nan_lock);
	}
	printf("nan: service %u (%s, name of %u bytes, info of %u, control %#x): %d, the firmware's number %u\n", id,
	    publish ? "published" : "looked for", ask->name.length, ask->info_length, control, error, service->handle);
	return error;
}

static int
service_stop(uint8_t id, bool publish)
{
	uint16_t handle = 0;
	bool found = false;

	lck_mtx_lock(&nan_lock);
	for (unsigned i = 0; i < nitems(nan_services); i++) {
		if (nan_services[i].used && nan_services[i].known && nan_services[i].publish == publish && nan_services[i].id == id) {
			handle = nan_services[i].handle;
			nan_services[i].used = false;
			found = true;
		}
	}
	lck_mtx_unlock(&nan_lock);
	return !found ? ENOENT : simple(publish ? NAN_PUBLISH_CANCEL_REQ : NAN_SUBSCRIBE_CANCEL_REQ, handle, "a service to end");
}

/* apple80211_nan_follow_up_transmit_data: { id, the peer's, u16 token, address, info[2048] at 10, u16 its length at 0x80a, ... } */
static int
follow_up(const uint8_t *record, uint32_t length)
{
	struct nan_message *m;
	uint16_t handle = 0, number, info_length;
	uint32_t match = 0;
	const uint32_t flags = 1;               /* of normal urgency, in a discovery window, and told when it is sent */
	bool found = false;

	if (length < 3360) {
		return EINVAL;
	}
	lck_mtx_lock(&nan_lock);
	for (unsigned i = 0; i < nitems(nan_services); i++) {
		const struct nan_service *service = &nan_services[i];

		for (unsigned k = 0; service->used && service->known && service->id == record[0] && k < nitems(nan_peers); k++) {
			if (nan_peers[k].handle == service->handle && nan_peers[k].instance == record[1] &&
			    memcmp(nan_peers[k].mac, record + 4, 6) == 0) {
				handle = service->handle;
				match = nan_peers[k].match;
				found = true;
			}
		}
	}
	lck_mtx_unlock(&nan_lock);
	if (!found) {
		return ENOENT;
	}
	m = message_new(NAN_FOLLOWUP_REQ, handle);
	if (m == NULL) {
		return ENOMEM;
	}
	message_put(m, &match, sizeof(match));
	message_put(m, &flags, sizeof(flags));
	message_set(m, SET_PEER_MAC, record + 4, 6);
	info_length = get16(record + 0x80a);
	if (info_length != 0) {
		message_set(m, info_length > 255 ? SET_EXTENDED_INFO : SET_SERVICE_INFO, record + 10, MIN(info_length, 1024));
	}
	number = message_number(m);
	lck_mtx_lock(&nan_lock);
	{
		struct nan_sent *sent = &nan_follow_ups[nan_follow_ups_next++ % nitems(nan_follow_ups)];

		sent->transaction = number;
		sent->token = get16(record + 2);
		sent->id = record[0];
		sent->instance = record[1];
		memcpy(sent->mac, record + 4, 6);
	}
	lck_mtx_unlock(&nan_lock);
	return message_send(m);
}

/* apple80211_nan_device_capability, by where wifip2pd puts each byte ("NAN Capabilities:" in its log) */
static void
device_capability(uint8_t *record)
{
	uint32_t has[24];
	uint16_t switch_time = 5;               /* ms to change the channel */

	if (!nan_capability_known) {
		(void)simple(NAN_CAPABILITIES_REQ, 0, "what the radio can do");
	}
	lck_mtx_lock(&nan_lock);
	memcpy(has, nan_capability, sizeof(has));       /* clusters, publishes, subscribes, name, filter, all filters, info, ... */
	lck_mtx_unlock(&nan_lock);
	record[0] = record[1] = 2;              /* antennas that send, that hear */
	record[2] = 1;                          /* VHT on the data channels */
	record[3] = 1 << 2 | 1 << 4;            /* 2.4 and 5 GHz */
	memcpy(record + 4, &switch_time, 2);
	record[7] = (uint8_t)MIN(has[1], nitems(nan_services) / 2);
	record[8] = (uint8_t)MIN(has[2], nitems(nan_services) / 2);
	record[9] = nitems(nan_peers);
	record[10] = 0;                         /* data paths: none until they are built */
	record[11] = 1;
	record[12] = 1;
}

/* ---- nan0 ---- */

static errno_t
nan_output(__unused ifnet_t ifp, mbuf_t packet)
{
	/* discovery only: data goes over interfaces of its own */
	mbuf_freem_list(packet);
	return 0;
}

void
hakios_nan_net_init(const struct ifnet_init_eparams *like)
{
	nan_init = *like;
	nan_init_set = true;
}

static void
nan_attach(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	ifnet_t ifp = NULL;
	errno_t error;

	nan_init.name = "nan";
	nan_init.unit = 0;
	nan_init.uniqueid = "hakios-nan0";
	nan_init.uniqueid_len = sizeof("hakios-nan0") - 1;
	nan_init.output = nan_output;
	error = ifnet_allocate_extended(&nan_init, &ifp);
	if (error == 0) {
		ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
		ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
		ifnet_set_mtu(ifp, ETHERMTU);
		ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
		error = ifnet_attach(ifp, NULL);
		if (error != 0) {
			ifnet_release(ifp);
		}
	}
	if (error != 0) {
		printf("nan: nan0 cannot be made: %d\n", error);
		return;
	}
	ifnet_set_lladdr(ifp, nan_address, sizeof(nan_address));
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	nan_ifp = ifp;
	(void)simple(NAN_CAPABILITIES_REQ, 0, "what the radio can do");
	HakiosWLANStart("nan0", nan_address);
	printf("nan: nan0 attached\n");
}

/* VIRTUAL_IF_CREATE on en0: { version, address, role, room for the name }. */
int
hakios_nan_create(struct apple80211req *request)
{
	struct {
		uint32_t version;
		uint8_t address[6], unused[2];
		uint32_t role;
		char name[16];
	} asked;
	static_assert(sizeof(asked) == 32);
	int error;

	if (request->req_len < sizeof(asked)) {
		return EINVAL;
	}
	error = copyin(request->req_data, &asked, sizeof(asked));
	if (error != 0) {
		return error;
	}
	printf("nan: an interface of role %u is asked for, version %u\n", asked.role, asked.version);
	if (asked.role != 9 || !hakios_nan_offered() || !nan_init_set) {
		return EOPNOTSUPP;
	}
	lck_mtx_lock(&nan_lock);
	if (nan_attach_call == NULL) {
		memcpy(nan_address, asked.address, sizeof(nan_address));
		nan_attach_call = thread_call_allocate_with_options(nan_attach, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
		if (nan_attach_call != NULL) {
			thread_call_enter(nan_attach_call);
		}
	}
	lck_mtx_unlock(&nan_lock);
	strlcpy(asked.name, "nan0", sizeof(asked.name));
	return nan_attach_call == NULL ? ENOMEM : copyout(&asked, request->req_data, sizeof(asked));
}

/* ---- the requests ---- */

struct nan_value {
	struct nan_value *next;
	int32_t type;
	uint32_t length;
	uint8_t bytes[];
};
static struct nan_value *nan_values;            /* what was set, by request: a get answers with it */

static int
value_set(int32_t type, const void *data, uint32_t length)
{
	struct nan_value *value = kalloc_data(sizeof(*value) + length, Z_WAITOK), **at;

	if (value == NULL) {
		return ENOMEM;
	}
	value->type = type;
	value->length = length;
	memcpy(value->bytes, data, length);
	lck_mtx_lock(&nan_lock);
	for (at = &nan_values; *at != NULL && (*at)->type != type; at = &(*at)->next) {
	}
	struct nan_value *old = *at;
	value->next = old != NULL ? old->next : NULL;
	*at = value;
	lck_mtx_unlock(&nan_lock);
	if (old != NULL) {
		kfree_data(old, sizeof(*old) + old->length);
	}
	return 0;
}

static uint32_t
value_get(int32_t type, void *data, uint32_t length)
{
	struct nan_value *value;
	uint32_t found = 0;

	lck_mtx_lock(&nan_lock);
	for (value = nan_values; value != NULL && value->type != type; value = value->next) {
	}
	if (value != NULL) {
		found = MIN(length, value->length);
		memcpy(data, value->bytes, found);
	}
	lck_mtx_unlock(&nan_lock);
	return found;
}

/* Requests that only set what the firmware decides by itself or what comes with what is not built: kept, so that a get gives it back. */
static bool
only_kept(int32_t type)
{
	switch (type) {
	case 269:                               /* INIT: what was set before is forgotten */
	case 270:                               /* CLUSTER_ID */
	case 271: case 272: case 274:           /* beacon periods, beacons sent */
	case 275: case 276: case 277: case 278: case 279:       /* elections, limits of signal */
	case 282: case 283: case 284: case 286: case 287: case 288: case 289: case 290: case 297:
	case 331:                               /* the role to take */
	case 579: case 580:                     /* attributes for the short frames */
	case 577:                               /* the country's code in the frames */
		return true;
	default:
		return false;
	}
}

errno_t
hakios_nan_ioctl(u_long command, void *data)
{
	struct apple80211req *request = data;
	const bool is_set = command == SIOCSA80211;
	const uint32_t length = request->req_len;
	uint8_t *record = NULL;
	char who[32] = "?";
	int error = 0;
	bool known = true;

	if (command == SIOCSIFLLADDR) {         /* iOS gives the interface another address now and then */
		memcpy(nan_address, ((const struct ifreq *)data)->ifr_addr.sa_data, sizeof(nan_address));
		(void)nan_configure(SET_SOURCE_MAC, nan_address, sizeof(nan_address));
		return ifnet_set_lladdr(nan_ifp, nan_address, sizeof(nan_address));
	}
	if (command != SIOCSA80211 && command != SIOCGA80211) {
		return EOPNOTSUPP;
	}
	if (length > 256 * 1024) {
		return EINVAL;
	}
	proc_selfname(who, sizeof(who));
	if (length != 0 && request->req_data != USER_ADDR_NULL) {
		record = kalloc_data(length, Z_WAITOK | Z_ZERO);
		if (record == NULL) {
			return ENOMEM;
		}
		if (is_set) {
			error = copyin(request->req_data, record, length);
		}
	}
	if (command == SIOCSA80211 && error == 0) {
		switch (request->req_type) {
		case 268:                       /* NAN_ENABLED */
			error = record == NULL ? EINVAL : nan_enable(record[0] != 0);
			break;
		case 281:                       /* NAN_MASTER_PREFERENCE */
			if (record != NULL && length >= 1 && record[0] >= 1 && record[0] <= 254) {
				nan_preference = record[0];
				error = nan_configure(SET_MASTER_PREFERENCE, &nan_preference, 1);
			}
			break;
		case 273:                       /* NAN_DW_AWAKE_PERIOD { 2.4 GHz, 5 GHz } */
			if (record == NULL || length < 2 || record[0] == 0 || record[0] > 5 || record[1] > 5) {
				error = EINVAL;
				break;
			}
			nan_windows[0] = record[0];
			nan_windows[1] = record[1];
			error = nan_configure(SET_WINDOWS_2G, &nan_windows[0], 4);
			if (error == 0) {
				error = nan_configure(SET_WINDOWS_5G, &nan_windows[1], 4);
			}
			break;
		case 333:                       /* NAN_FAST_DISCOVERY { u8 on, u32 the interval in units of 1024 us, a schedule } */
			if (record == NULL || length < 8 || (record[0] && get32(record + 4) == 0)) {
				error = EINVAL;
				break;
			}
			nan_beacons = record[0] ? MIN(get32(record + 4), 1000) * 1024 / 1000 : 100;
			error = nan_configure(SET_BEACON_INTERVAL, &nan_beacons, sizeof(nan_beacons));
			break;
		case 300:                       /* NAN_PUBLISH, _CANCEL_PUBLISH, _SUBSCRIBE, _CANCEL_SUBSCRIBE */
		case 303:
			error = record == NULL ? EINVAL : service_start(record, length, request->req_type == 300);
			break;
		case 301:
		case 306:
			error = record == NULL ? EINVAL : service_stop(record[0], request->req_type == 301);
			break;
		case 307:                       /* NAN_FOLLOW_UP_TRANSMIT */
			error = record == NULL ? EINVAL : follow_up(record, length);
			break;
		case 330:                       /* NAN_VENDOR_PAYLOAD */
			if (record != NULL && nan_running) {
				vendor_payload(record, length);
			}
			break;
		default:
			known = only_kept(request->req_type);
			error = known ? 0 : EOPNOTSUPP;
		}
		if (error == 0 && record != NULL && length <= 512) {
			error = value_set(request->req_type, record, length);
		}
	} else if (error == 0) {
		switch (request->req_type) {
		case 96: {                      /* VIRTUAL_IF_ROLE */
			const uint32_t role = 9;
			request->req_val = (int32_t)role;
			if (record != NULL && length >= 4) {
				memcpy(record, &role, 4);
			}
			break;
		}
		case 97:                        /* VIRTUAL_IF_PARENT */
			if (record != NULL) {
				strlcpy((char *)record, "en0", length);
			}
			break;
		case 12:
		case 19:
			kfree_data(record, length);
			return hakios_apple80211_ioctl(command, data, false);
		case 268:
			if (record != NULL) {
				record[0] = nan_running;
			}
			break;
		case 270:
			if (record != NULL && length >= 6) {
				memcpy(record, nan_cluster, 6);
			}
			break;
		case 273:                       /* NAN_DW_AWAKE_PERIOD: every window of 2.4 GHz, none of 5 */
			if (record != NULL && value_get(273, record, length) == 0) {
				record[0] = 1;
			}
			break;
		case 281:
			if (record != NULL) {
				record[0] = nan_preference;
			}
			break;
		case 275:                       /* NAN_HOST_ELECTION: the firmware holds the elections, unless told otherwise */
		case 282:                       /* the number drawn for the election, and the hops */
		case 284:
			if (record != NULL) {
				(void)value_get(request->req_type, record, length);
			}
			break;
		case 287:                       /* NAN_MASTER_CHANNEL */
			if (record != NULL) {
				record[0] = 6;
			}
			break;
		case 288:
			if (record != NULL) {
				record[0] = 149;
			}
			break;
		case 280:
			if (record != NULL && length >= sizeof(struct nan_device_info)) {
				device_info((struct nan_device_info *)(void *)record);
			}
			break;
		case 323:
			if (record != NULL && length >= 48) {
				device_capability(record);
			}
			break;
		default:
			known = record != NULL && value_get(request->req_type, record, length) != 0;
			error = known ? 0 : EOPNOTSUPP;
		}
		if (error == 0 && record != NULL) {
			error = copyout(record, request->req_data, length);
		}
	}
	printf("nan: %s %s %d, value %d, %u bytes: %d%s\n", who, is_set ? "sets" : "gets", request->req_type, request->req_val, length,
	    error, known ? "" : " (NOT BUILT)");
	if (is_set && record != NULL && !known) {
		hex("set", record, length);
	}
	if (record != NULL) {
		kfree_data(record, length);
	}
	return error;
}
