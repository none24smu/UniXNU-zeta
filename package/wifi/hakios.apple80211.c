/*
 * Darwin-on-hakios: Apple80211, answered in the kernel.
 *
 * iOS's Wi-Fi side -- wifid, and through it Settings and the status bar -- talks to a Wi-Fi
 * driver in requests that were once ioctls and are, where the driver offers no user client,
 * ioctls still: SIOCGA80211 and SIOCSA80211 on any socket, with a struct apple80211req that
 * names the interface, a request type, a value, and a buffer in the caller's memory
 * (IO80211.framework: Apple80211Get/Set and their kin all end there). XNU hands an interface
 * ioctl it does not know to the interface, so they arrive in bsd/dev/hakios_net.c, which
 * passes them here when its link is a radio.
 *
 * What is asked is answered from the station boundary (sys/hakios.sta.h): the radio's power,
 * its channels, a scan and what it heard, the network joined. What happens there by itself is
 * told to iOS the way a driver tells it: kernel events of class 6 (IEEE 802.11), subclass 1,
 * whose code is Apple80211's own event number and whose data begins with the interface's name
 * in 16 bytes (IO80211.framework reads them from a PF_SYSTEM socket and compares the name).
 *
 * Every request is still written to the log -- who asks, get or set, the type, the value, the
 * length -- because which of them wifid needs is found that way. Never what a request carries:
 * a network's name or its key may be in there.
 *
 * The request types and the layouts are Apple's. The old ones are as the headers of its open
 * IO80211 sources once described them (apple80211_ioctl.h, apple80211_var.h); where iOS 16.5
 * differs the layout was read out of IO80211.framework of 16.5, which fills and reads the same
 * structures on the other side (Apple80211GetWithIOCTL, _getScanData, _addScanResultToList,
 * _performAssociation, _dispatchAsyncAssocEvent, _dispatchLinkChangedEvent).
 *
 * A join: ASSOCIATE (20) carries the network's name, perhaps its access point, and the
 * passphrase as typed (the framework does not make the key of it), and is answered at once;
 * when the station has joined or failed, event 9 says so, and ASSOCIATE_RESULT (21) gives the
 * outcome as one of Apple80211's result numbers, which the framework turns into its errors:
 * 1 success, 21 "invalid PMK" (a wrong passphrase), 9 a timeout, 2 anything else.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/hakios.input.h>
#include <sys/hakios.lx.h>
#include <sys/hakios.net.h>
#include <sys/hakios.sta.h>
#include <sys/sockio.h>
#include <sys/systm.h>

extern int hakios_log(const char *format, ...) __printflike(1, 2);
#undef printf
#define printf hakios_log

#define SIOCSA80211             0x802869c8u     /* _IOW('i', 200, struct apple80211req) */
#define SIOCGA80211             0xc02869c9u     /* _IOWR('i', 201, struct apple80211req) */

struct apple80211req {
	char req_if_name[16];
	int32_t req_type;
	int32_t req_val;
	uint32_t req_len;
	user_addr_t req_data __attribute__((aligned(8)));
};

/* (as far as they have come by: the names help reading the log) */
static const char *
type_name(int32_t type)
{
	static const struct {
		int32_t type;
		const char *name;
	} names[] = {
		{ 1, "SSID" }, { 2, "AUTH_TYPE" }, { 3, "CIPHER_KEY" }, { 4, "CHANNEL" }, { 5, "POWERSAVE" }, { 6, "PROTMODE" },
		{ 7, "TXPOWER" }, { 8, "RATE" }, { 9, "BSSID" }, { 10, "SCAN_REQ" }, { 11, "SCAN_RESULT" }, { 12, "CARD_CAPABILITIES" },
		{ 13, "STATE" }, { 14, "PHY_MODE" }, { 15, "OP_MODE" }, { 16, "RSSI" }, { 17, "NOISE" }, { 18, "INT_MIT" }, { 19, "POWER" },
		{ 20, "ASSOCIATE" }, { 21, "ASSOCIATE_RESULT" }, { 22, "DISASSOCIATE" }, { 23, "STATUS_DEV_NAME" }, { 24, "IBSS_MODE" },
		{ 25, "HOST_AP_MODE" }, { 26, "AP_MODE" }, { 27, "SUPPORTED_CHANNELS" }, { 28, "LOCALE" }, { 29, "DEAUTH" },
		{ 30, "COUNTERMEASURES" }, { 32, "RATE_SET" }, { 42, "STATION_LIST" }, { 43, "DRIVER_VERSION" },
		{ 44, "HARDWARE_VERSION" }, { 46, "RSN_IE" }, { 47, "BACKGROUND_SCAN" }, { 48, "AP_IE_LIST" }, { 49, "STATS" },
		{ 50, "ASSOCIATION_STATUS" }, { 51, "COUNTRY_CODE" }, { 54, "RADIO_INFO" }, { 57, "MCS" }, { 66, "MCS_INDEX_SET" },
		{ 79, "STA_STATS" }, { 80, "ROAM_THRESH" }, { 85, "IE" }, { 86, "SCAN_REQ_MULTIPLE" }, { 87, "BTCOEX_MODE" },
		{ 90, "SCANCACHE_CLEAR" }, { 94, "VIRTUAL_IF_CREATE" }, { 95, "VIRTUAL_IF_DELETE" },
		{ 96, "VIRTUAL_IF_ROLE" }, { 97, "VIRTUAL_IF_PARENT" }, { 103, "CURRENT_NETWORK" },
		{ 106, "RSSI_BOUNDS" }, { 107, "ROAM" }, { 115, "POWER_DEBUG_INFO" },
		{ 117, "AWDL_SYNC_ENABLED" }, { 120, "AWDL_PEER_SERVICE_REQUEST" },
		{ 207, "CHANNELS_INFO" }, { 254, "HW_SUPPORTED_CHANNELS" },
		{ 389, "USERSPACE_P2P_OPTIONS" }, { 415, "POST_PRESENCE_DONE" }, { 423, "COUNTRY_BAND_SUPPORT" },
		{ 450, "GATEWAY_ADDRESS" }, { 482, "INTERFACE_SETTING" },
		{ 564, "EVENT_FILTER" }, { 566, "HAS_BATTERY" },
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (names[i].type == type) {
			return names[i].name;
		}
	}
	return "?";
}

/* ---- the layouts ------------------------------------------------------------------------------------------ */

#define CHANNEL_20MHZ           0x2u
#define CHANNEL_2GHZ            0x8u
#define CHANNEL_5GHZ            0x10u
#define CHANNEL_ACTIVE          0x80u           /* the radio may send there */
#define CHANNEL_DFS             0x100u

struct apple80211_channel {
	uint32_t version, channel, flags;
};

/* SUPPORTED_CHANNELS (27) and HW_SUPPORTED_CHANNELS (254): 4824 bytes */
struct apple80211_channels {
	uint32_t version, count;
	struct apple80211_channel channels[401];
	uint32_t unused;
};

/* CHANNELS_INFO (207): 10016 bytes; of each channel a byte in each of several rows, and a word of flags */
struct apple80211_channels_info {
	uint8_t unknown_0[12];
	uint16_t count;
	uint8_t unknown_1[800];
	uint8_t number[400], indoor[400], dfs[400], passive[400], wide_40[400], wide_80[400];
	uint8_t unknown_2[1602];
	uint32_t flags[400];
	uint8_t unknown_3[3600];
} __attribute__((packed));

/* SCAN_REQ (10): 5456 bytes. iOS 26 sends 5528 whose first 0x1548 are these (fields added at 0x1310 and from 0x154c on) */
struct apple80211_scan_request {
	uint32_t version, bss_type;
	uint8_t bssid[6], unused_0[2];
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint32_t scan_type;                     /* 1: asking, 2: listening only */
	uint32_t phy_mode;
	uint16_t dwell_ms, unused_1;
	uint32_t rest_ms;
	uint32_t channel_count;
	struct apple80211_channel channels[400];
	uint64_t flags;
	uint32_t unused_2;
	uint32_t name_count;                    /* networks asked for by name, each in 56 bytes */
	uint8_t names[10][56];
	uint32_t short_ssid, unused_3;
};

/*
 * SCAN_RESULT (11) and CURRENT_NETWORK (103): 1164 bytes. iOS 26 asks with 2272: the same fields, room for 2048
 * bytes of elements, and fields of its own from 0x8d0 on, which are left 0.
 */
struct apple80211_scan_result {
	uint32_t version;
	struct apple80211_channel channel;
	uint16_t noise_known;
	int16_t noise, snr, rssi;
	uint16_t beacon_interval, capability;
	uint8_t bssid[6];
	uint8_t rate_count, unused_0;
	uint32_t rates[15];                     /* Mbit/s */
	uint8_t ssid_length, ssid[32], unused_1[3];
	uint32_t age_ms;
	uint8_t flags, unused_2;
	uint16_t elements_length;               /* comes in as the room there is */
	uint8_t elements[1024];
};

/* ASSOCIATE (20): 592 bytes; of what follows the key (the RSN element wifid built, flags) nothing is used */
struct apple80211_assoc {
	uint32_t version;
	uint16_t mode, auth_lower, auth_upper, unused_0;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;   /* cipher 10: a passphrase as typed; 6: the key (from 64 hex digits) */
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x250 - 0x88];
};

/*
 * ASSOCIATE as iOS 26 sends it: 908 bytes, the two authentication fields 32 bits wide, so everything after them is 4
 * bytes further on (IO80211's Apple80211AssociateAsync: the name's length at 0x10, the access point at 0x34, the
 * key's length and kind at 0x40 and 0x44, the key at 0x4c).
 */
struct apple80211_assoc_26 {
	uint32_t version;
	uint16_t mode, unused_0;
	uint32_t auth_lower, auth_upper;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x38c - 0x8c];
};

#define CIPHER_PMK              6
#define CIPHER_PASSPHRASE       10

/* the SSID and BSSID events' data (IO80211's WiFiDeviceClient::getLinkStatus reads both, empty means "not on a net") */
struct apple80211_ssid_changed {
	uint32_t version, ssid_length;
	uint8_t ssid[32];
};
struct apple80211_bssid_changed {
	uint32_t version;
	uint8_t bssid[6], unused[10];
};

/* the power event's data (IO80211's apple80211_power_data: the radio's new state) */
struct apple80211_power_changed {
	uint32_t version, state;
};

/* the link event's data (at least 32 bytes, or the framework drops the event) */
struct apple80211_link_changed {
	uint8_t down, unused_0[3];
	int32_t rssi;
	uint16_t snr, noise;
	uint8_t unused_1[4];
	uint8_t involuntary, unused_2[3];
	uint32_t reason, subreason;
	uint8_t unused_3[4];
};

/* LQM event data (iOS 26 requires 0x1d8 bytes and reads the RSSI valid flag at +0 and its value at +4) */
struct apple80211_lqm_changed {
	uint8_t rssi_known, unused_0[3];
	int32_t rssi;
	uint8_t unused_1[0x1d0];
};

/* the association-done event's data (IO80211 _dispatchAsyncAssocEvent reads +0x1c0, +0x1c4, +0x1c8) */
struct apple80211_assoc_done {
	uint8_t unused[0x1c0];
	uint32_t status, result, flags;
};

_Static_assert(sizeof(struct apple80211_assoc) == 592 && offsetof(struct apple80211_assoc, key) == 0x48,
    "the association request as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_assoc_26) == 908 && offsetof(struct apple80211_assoc_26, ssid_length) == 0x10 &&
    offsetof(struct apple80211_assoc_26, bssid) == 0x34 && offsetof(struct apple80211_assoc_26, key_cipher) == 0x44 &&
    offsetof(struct apple80211_assoc_26, key) == 0x4c, "the association request as iOS 26 has it");
_Static_assert(sizeof(struct apple80211_link_changed) == 32 && offsetof(struct apple80211_link_changed, reason) == 0x14,
    "the link event as iOS 16.5 reads it");
_Static_assert(sizeof(struct apple80211_lqm_changed) == 0x1d8 && offsetof(struct apple80211_lqm_changed, rssi) == 4,
    "the LQM event as iOS 26 reads it");
_Static_assert(sizeof(struct apple80211_assoc_done) == 0x1cc && offsetof(struct apple80211_assoc_done, result) == 0x1c4 &&
    offsetof(struct apple80211_assoc_done, flags) == 0x1c8, "the association event as iOS 26 reads it");
_Static_assert(sizeof(struct apple80211_channels) == 4824, "the channel list as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_channels_info) == 10016 && offsetof(struct apple80211_channels_info, number) == 0x32e &&
    offsetof(struct apple80211_channels_info, flags) == 0x12d0, "the channels' description as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_request) == 5456 && offsetof(struct apple80211_scan_request, channels) == 0x48 &&
    offsetof(struct apple80211_scan_request, flags) == 0x1308 && offsetof(struct apple80211_scan_request, names) == 0x1318,
    "the scan request as iOS 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_result) == 1164 && offsetof(struct apple80211_scan_result, ssid_length) == 0x60 &&
    offsetof(struct apple80211_scan_result, age_ms) == 0x84 && offsetof(struct apple80211_scan_result, elements) == 0x8c,
    "a scan's result as iOS 16.5 has it");

/* Apple80211's events (APPLE80211_M_...) */
enum { EVENT_POWER_CHANGED = 1, EVENT_SSID_CHANGED = 2, EVENT_BSSID_CHANGED = 3, EVENT_LINK_CHANGED = 4, EVENT_ASSOC_DONE = 9,
       EVENT_SCAN_DONE = 10, EVENT_LQM_CHANGED = 39 };

static const char interface_name[16] = "en0";   /* (bsd/dev/hakios_net.c makes one interface, and that is its name) */

static LCK_GRP_DECLARE(apple80211_lock_group, "hakios-apple80211");
static LCK_MTX_DECLARE(apple80211_lock, &apple80211_lock_group);
/*
 * SCAN_RESULT is asked once per access point until EIO, and the framework keeps the same req_data buffer
 * through a whole such loop (IO80211 _dispatchAsyncScanEvent), so the buffer's address stands in for the
 * per-handle iteration cursor the real user client keeps. A loop that reaches the end frees its slot for
 * whatever reuses the address next; a new scan clears the table.
 */
static struct {
	user_addr_t data;
	unsigned next;
} result_readers[16];
static uint32_t join_result = 0xffff;           /* of the last join asked for: 0xffff while it runs, then Apple80211's number */
static uint64_t join_requested_usec;
static bool join_requested;
static uint8_t event_filter[32];
static bool event_filter_set;

/* ---- channels ---------------------------------------------------------------------------------------- */

static unsigned
channel_number(unsigned frequency)
{
	return frequency == 2484 ? 14 : frequency < 4000 ? (frequency - 2407) / 5 : (frequency - 5000) / 5;
}

static unsigned
channel_frequency(const struct apple80211_channel *channel)
{
	bool low = channel->flags & CHANNEL_2GHZ ? true : channel->flags & CHANNEL_5GHZ ? false : channel->channel <= 14;

	if (channel->channel == 0 || channel->channel > 196 || (channel->flags & 0x2000)) {     /* (0x2000: 6 GHz) */
		return 0;
	}
	return low ? (channel->channel == 14 ? 2484 : 2407 + 5 * channel->channel) : 5000 + 5 * channel->channel;
}

static void
channel_fill(struct apple80211_channel *channel, unsigned frequency, unsigned flags)
{
	channel->version = 1;
	channel->channel = channel_number(frequency);
	channel->flags = CHANNEL_20MHZ | (frequency < 4000 ? CHANNEL_2GHZ : CHANNEL_5GHZ) | (flags & HAKIOS_STA_CHANNEL_PASSIVE ?
	    0 : CHANNEL_ACTIVE) | (flags & HAKIOS_STA_CHANNEL_RADAR ? CHANNEL_DFS : 0);
}

/* ---- what the caller is given back ------------------------------------------------------------------- */

/* At most as many bytes as it has room for. */
static int
give(const struct apple80211req *request, const void *data, size_t length)
{
	return request->req_data == USER_ADDR_NULL ? 0 : copyout(data, request->req_data, length < request->req_len ? length :
	       request->req_len);
}

static int16_t
signal_to_noise(int16_t rssi, int16_t noise)
{
	return rssi && noise ? rssi - noise : 0;
}

/* An access point in the form a scan's result has; the caller has said how much room for elements there is. */
static int
give_network(const struct apple80211req *request, const struct hakios_sta_bss *bss)
{
	/* (all the room the caller gave, the part after our fields 0: iOS 26 reads fields of its own there) */
	size_t size = request->req_len > sizeof(struct apple80211_scan_result) && request->req_len <= 4096 ? request->req_len :
	    sizeof(struct apple80211_scan_result);
	struct apple80211_scan_result *result = kalloc_data(size, Z_WAITOK | Z_ZERO);
	unsigned room = sizeof(result->elements);
	int error;

	if (result == NULL) {
		return ENOMEM;
	}
	if (request->req_len >= sizeof(*result) && copyin(request->req_data, result, offsetof(struct apple80211_scan_result,
	    elements)) == 0 && result->elements_length < room) {
		room = result->elements_length;
	}
	bzero(result, sizeof(*result));
	result->version = 1;
	channel_fill(&result->channel, bss->frequency, 0);
	result->noise_known = bss->noise != 0;
	result->noise = bss->noise;
	result->rssi = bss->rssi != 0 ? bss->rssi : -55;
	result->snr = signal_to_noise(bss->rssi, bss->noise);
	result->beacon_interval = bss->beacon_interval;
	result->capability = bss->capability;
	memcpy(result->bssid, bss->bssid, sizeof(result->bssid));
	result->ssid_length = bss->ssid_length;
	memcpy(result->ssid, bss->ssid, bss->ssid_length);
	result->age_ms = bss->age_ms;
	if (size >= 0x8e0) {
		/* iOS 26 reads TIMESTAMP as a signed 64-bit number at 0x8d0: the time it was heard, in nanoseconds of continuous time */
		uint64_t heard_at;
		absolutetime_to_nanoseconds(mach_absolute_time(), &heard_at);
		uint64_t age_ns = (uint64_t)bss->age_ms * NSEC_PER_MSEC;
		*(uint64_t *)((char *)result + 0x8d0) = heard_at > age_ns ? heard_at - age_ns : heard_at;
	}
	result->elements_length = (uint16_t)(bss->elements_length <= room ? bss->elements_length : 0);
	memcpy(result->elements, bss->elements, result->elements_length);
	/* the rates it says it has (elements 1 and 50: units of 500 kbit/s, the top bit marks the ones everybody must have) */
	for (unsigned at = 0; at + 2 <= bss->elements_length && at + 2 + bss->elements[at + 1] <= bss->elements_length;
	    at += 2 + bss->elements[at + 1]) {
		for (unsigned i = 0; (bss->elements[at] == 1 || bss->elements[at] == 50) && i < bss->elements[at + 1]; i++) {
			unsigned rate = (bss->elements[at + 2 + i] & 0x7f) / 2;

			if (rate != 0 && rate <= 54 && result->rate_count < 15) {
				result->rates[result->rate_count++] = rate;
			}
		}
	}
	error = give(request, result, size);
	kfree_data(result, size);
	return error;
}

/* ---- get ---------------------------------------------------------------------------------------------- */

static void post(uint32_t code, const void *data, uint32_t length);
static void post_lqm(int16_t rssi);

static int
get(struct apple80211req *request)
{
	struct hakios_sta_state *state;
	int error = 0;

	switch (request->req_type) {
	case 5:                                 /* POWERSAVE */
		request->req_val = hakios_sta_is_powersave() ? 1 : 0;
		return 0;
	case 106: {                             /* RSSI_BOUNDS */
		struct {
			uint32_t version;
			int32_t rssi_min, rssi_max, rssi_threshold;
		} answer = { .version = 1, .rssi_min = -100, .rssi_max = 0, .rssi_threshold = -80 };

		return give(request, &answer, sizeof(answer));
	}
	case 43:
	case 44: {                              /* the driver's and the hardware's name: the text alone, in 256 bytes */
		static const char name[256] = "hakios: ath12k for the WCN7850";

		return give(request, name, sizeof(name));
	}
	case 12: {
		/*
		 * What the card can do, a bit each (apple80211_var.h: APPLE80211_CAP_*): the 21 bytes are the
		 * bits alone, from the first (the framework hands in a buffer that begins after the old
		 * header's version word). AES, AES-CCM, power management, short slot and preamble, WPA2, WME,
		 * short guard interval at 20 MHz. Read wrong, the framework sees no WPA2 and builds no join
		 * for a WPA2 network ("Unable to join").
		 */
		uint8_t bits[21] = { 0 };         /* 23G90 accepts indices 0..167, including AWDL at 32 */
		static const uint8_t has[] = { 2, 3, 6, 9, 10, 14, 17, 19 };

		for (unsigned i = 0; i < sizeof(has); i++) {
			bits[has[i] / 8] |= (uint8_t)(1u << (has[i] % 8));
		}
		if (lx_os_awdl_address()) {
			bits[32 / 8] |= 1;
		}
		return give(request, bits, sizeof(bits));
	}
	case 19: {                              /* the radio's power: one radio. Until the driver is up it counts as on: it */
		struct {                        /* is being brought up, and iOS asks this once, early */
			uint32_t version, radios, state[4];
		} answer = { .version = 1, .radios = 1, .state = { !hakios_sta_present() || hakios_sta_powered() } };

		return give(request, &answer, sizeof(answer));
	}
	case 14: {                              /* PHY_MODE: 802.11a/b/g/n/ac/ax */
		struct {
			uint32_t version, supported, active;
		} answer = { .version = 1, .supported = 0x1fcu, .active = 0x80u };

		request->req_val = 0x80;
		return give(request, &answer, sizeof(answer));
	}
	case 15:                                /* the mode: a station (APPLE80211_M_STA) */
		request->req_val = 1;
		return 0;
	case 51: {                              /* COUNTRY_CODE */
		static const char cc[4] = HAKIOS_STA_COUNTRY;

		return give(request, cc, sizeof(cc));
	}
	case 55:                                /* GUARD_INTERVAL */
		request->req_val = 1;
		return 0;
	case 57: {                              /* MCS: an association's, none without one (PROBE A7) */
		struct hakios_sta_state *joined = kalloc_data(sizeof(*joined), Z_WAITOK | Z_ZERO);
		int answer = ENOMEM;

		if (joined != NULL) {
			hakios_sta_state(joined);
			answer = joined->phase == HAKIOS_STA_JOINED ? 0 : ENXIO;
			kfree_data(joined, sizeof(*joined));
		}
		if (answer == 0)
			request->req_val = 7;
		return answer;
	}
	case 87:                                /* BTCOEX_MODE */
		request->req_val = 0;
		return 0;
	case 353: {                             /* 802.11ax/be state */
		uint8_t zero[16] = { 0 };

		request->req_val = 0;
		return give(request, zero, sizeof(zero));
	}
	case 27:
	case 254: {                             /* the channels the radio may tune to */
		struct apple80211_channels *answer;
		struct hakios_sta_channel channels[96];
		unsigned count = hakios_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->version = 1;
		answer->count = count;
		for (unsigned i = 0; i < count; i++) {
			channel_fill(&answer->channels[i], channels[i].frequency, channels[i].flags);
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 207: {                             /* ... and more of each */
		struct apple80211_channels_info *answer;
		struct hakios_sta_channel channels[96];
		unsigned count = hakios_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->count = (uint16_t)count;
		for (unsigned i = 0; i < count; i++) {
			struct apple80211_channel channel;

			channel_fill(&channel, channels[i].frequency, channels[i].flags);
			answer->number[i] = (uint8_t)channel.channel;
			answer->dfs[i] = (channels[i].flags & HAKIOS_STA_CHANNEL_RADAR) != 0;
			answer->passive[i] = (channels[i].flags & HAKIOS_STA_CHANNEL_PASSIVE) != 0;
			answer->flags[i] = channel.flags;
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 21:                                /* how the last join went (0xffff: not over yet) */
		lck_mtx_lock(&apple80211_lock);
		request->req_val = (int32_t)join_result;
		lck_mtx_unlock(&apple80211_lock);
		return 0;
	case 11: {                              /* what the last scan heard, one access point a request; EIO: that was all */
		struct hakios_sta_bss *bss = kalloc_data(sizeof(*bss), Z_WAITOK);
		unsigned index = 0, r;
		bool there;

		if (bss == NULL) {
			return ENOMEM;
		}
		lck_mtx_lock(&apple80211_lock);
		for (r = 0; r < sizeof(result_readers) / sizeof(result_readers[0]) && result_readers[r].data !=
		     request->req_data; r++) {
		}
		if (r == sizeof(result_readers) / sizeof(result_readers[0])) {
			for (r = 0; r < sizeof(result_readers) / sizeof(result_readers[0]) && result_readers[r].data != 0;
			     r++) {
			}
			if (r == sizeof(result_readers) / sizeof(result_readers[0])) {
				r = 0;          /* full: reuse a slot; whatever reader is left on it starts over */
			}
			result_readers[r].data = request->req_data;
			result_readers[r].next = 0;
		}
		index = result_readers[r].next++;
		lck_mtx_unlock(&apple80211_lock);
		there = hakios_sta_heard(index, bss);
		error = there ? give_network(request, bss) : EIO;
		if (!there) {
			lck_mtx_lock(&apple80211_lock);
			result_readers[r].data = 0;
			result_readers[r].next = 0;
			lck_mtx_unlock(&apple80211_lock);
		}
		kfree_data(bss, sizeof(*bss));
		return error;
	}
	default:
		break;
	}

	/* the rest is about the network joined, and there is none unless the station says so */
	if ((state = kalloc_data(sizeof(*state), Z_WAITOK)) == NULL) {
		return ENOMEM;
	}
	hakios_sta_state(state);
	switch (request->req_type) {
	case 13:                                /* the state: APPLE80211_S_INIT 0, _SCAN 1, _AUTH 2, _ASSOC 3, _RUN 4 */
		request->req_val = state->phase == HAKIOS_STA_JOINED ? 4 : state->phase == HAKIOS_STA_JOINING ? 2 :
		    state->phase == HAKIOS_STA_SCANNING ? 1 : 0;
		if (state->phase == HAKIOS_STA_JOINED) {
			post_lqm(state->bss.rssi);
		}
		break;
	case 8:                                 /* RATE (Mbit/s) */
		if (state->phase != HAKIOS_STA_JOINED || !state->tx_mbps) {
			error = ENXIO;
		} else {
			request->req_val = (int32_t)state->tx_mbps;
		}
		break;
	case 1:                                 /* its name; the length goes back in the request */
		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else if ((error = give(request, state->bss.ssid, state->bss.ssid_length)) == 0) {
			request->req_len = state->bss.ssid_length;
		}
		break;
	case 9:                                 /* its access point's address */
		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, state->bss.bssid, 6);
		break;
	case 29: {                              /* DEAUTH: why the last association ended (PROBE A7) */
		struct {
			uint32_t version;
			uint16_t reason;        /* 802.11 reason code; 8, leaving the BSS, when none is joined */
			uint8_t  address[6];
		} deauth = { .version = 1, .reason = state->phase == HAKIOS_STA_JOINED ? 0 : 8 };

		error = give(request, &deauth, sizeof(deauth));
		break;
	}
	case 4: {                               /* its channel */
		struct {
			uint32_t version;
			struct apple80211_channel channel;
		} answer = { .version = 1 };

		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else {
			channel_fill(&answer.channel, state->bss.frequency, 0);
			error = give(request, &answer, sizeof(answer));
		}
		break;
	}
	case 16: {                              /* how strongly it is heard: dBm, per radio and all together, twice over */
		int32_t rssi = state->bss.rssi != 0 ? state->bss.rssi : -55;
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} answer = { .version = 1, .radios = 1, .each = { rssi }, .all = rssi,
			     .each_ext = { rssi }, .all_ext = rssi };

		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else {
			error = give(request, &answer, sizeof(answer));
			post_lqm(state->bss.rssi);
		}
		break;
	}
	case 17: {                              /* NOISE (dBm, same layout as RSSI) */
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} answer = { .version = 1, .radios = 1, .each = { state->bss.noise }, .all = state->bss.noise,
			     .each_ext = { state->bss.noise }, .all_ext = state->bss.noise };

		error = state->phase != HAKIOS_STA_JOINED || !state->bss.noise ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 103:                               /* all of it, as a scan's result */
		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else {
			error = give_network(request, &state->bss);
			post_lqm(state->bss.rssi);
		}
		break;
	case 2: {                               /* how it was joined: open system, then WPA2 with a passphrase */
		struct {
			uint32_t version, lower, upper, extended;
		} answer = { .version = 1, .lower = 1, .upper = 8 };

		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	default:
		error = EOPNOTSUPP;
		break;
	}
	kfree_data(state, sizeof(*state));
	return error;
}

/* ---- set ---------------------------------------------------------------------------------------------- */

static int
set_scan(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_scan_request *asked;
	struct hakios_sta_scan *what;
	unsigned unknown = 0;
	int error;

	if (request->req_len < sizeof(*asked)) {
		return EINVAL;
	}
	if (!hakios_sta_present()) {
		return EBUSY;                   /* (the radio is still being brought up: the framework tries again) */
	}
	asked = kalloc_data(sizeof(*asked), Z_WAITOK);
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (asked == NULL || what == NULL || (error = copyin(request->req_data, asked, sizeof(*asked))) != 0) {
		error = asked == NULL || what == NULL ? ENOMEM : error;
		goto out;
	}
	if (asked->ssid_length <= sizeof(what->ssid)) {
		what->ssid_length = (uint8_t)asked->ssid_length;
		memcpy(what->ssid, asked->ssid, asked->ssid_length);
	}
	what->passive = asked->scan_type == 2;
	what->dwell_ms = asked->dwell_ms;
	/* (more channels than there is room to name: every channel) */
	for (unsigned i = 0; i < asked->channel_count && i < 400 && asked->channel_count <= 64; i++) {
		unsigned frequency = channel_frequency(&asked->channels[i]);

		if (frequency != 0) {
			what->frequencies[what->frequency_count++] = (uint16_t)frequency;
		} else {
			unknown++;
		}
	}
	snprintf(said, said_size, " (a scan: type %u, %u channels of which %u are not the radio's, %u ms on each, a name of %u bytes, "
	    "%u more names, flags %#llx)", asked->scan_type, asked->channel_count, unknown, asked->dwell_ms, asked->ssid_length,
	    asked->name_count, asked->flags);
	if (asked->channel_count != 0 && asked->channel_count <= 64 && what->frequency_count == 0) {
		error = EINVAL;                 /* (nothing of what is asked for is a channel of this radio's) */
	} else {
		lck_mtx_lock(&apple80211_lock);
		error = hakios_sta_ask_scan(what);
		if (error == 0) {
			bzero(result_readers, sizeof(result_readers));
		}
		lck_mtx_unlock(&apple80211_lock);
	}
out:
	if (asked != NULL) {
		kfree_data(asked, sizeof(*asked));
	}
	if (what != NULL) {
		kfree_data(what, sizeof(*what));
	}
	return error;
}

/* iOS 26's association request, into the fields of iOS 16.5's that set_join() reads */
static int
assoc_26(const struct apple80211req *request, struct apple80211_assoc *asked)
{
	struct apple80211_assoc_26 *sent = kalloc_data(sizeof(*sent), Z_WAITOK | Z_ZERO);
	int error;

	if (sent == NULL) {
		return ENOMEM;
	}
	error = copyin(request->req_data, sent, offsetof(struct apple80211_assoc_26, rest));
	if (error == 0) {
		asked->version = sent->version;
		asked->mode = sent->mode;
		asked->auth_lower = (uint16_t)sent->auth_lower;
		asked->auth_upper = (uint16_t)sent->auth_upper;
		asked->ssid_length = sent->ssid_length;
		memcpy(asked->ssid, sent->ssid, sizeof(asked->ssid));
		memcpy(asked->bssid, sent->bssid, sizeof(asked->bssid));
		asked->key_length = sent->key_length;
		asked->key_cipher = sent->key_cipher;
		memcpy(asked->key, sent->key, sizeof(asked->key));
	}
	memset_s(sent, sizeof(*sent), 0, sizeof(*sent));
	kfree_data(sent, sizeof(*sent));
	return error;
}

static int
set_join(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_assoc *asked;
	struct hakios_sta_join *what;
	int error;

	if (request->req_len < offsetof(struct apple80211_assoc, rest)) {
		return EINVAL;
	}
	asked = kalloc_data(sizeof(*asked), Z_WAITOK | Z_ZERO);
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (asked == NULL || what == NULL) {
		error = ENOMEM;
		goto out;
	}
	if (request->req_len == sizeof(struct apple80211_assoc_26)) {
		error = assoc_26(request, asked);
	} else {
		error = copyin(request->req_data, asked, offsetof(struct apple80211_assoc, rest));
	}
	if (error != 0) {
		goto out;
	}
	/* (lengths and kinds only: the name, the access point and the key stay out of the log) */
	snprintf(said, said_size, " (a join: a name of %u bytes, %s access point, authentication %#x/%#x, a key of %u bytes of kind %u)",
	    asked->ssid_length, asked->bssid[0] | asked->bssid[1] | asked->bssid[2] | asked->bssid[3] | asked->bssid[4] |
	    asked->bssid[5] ? "a given" : "any", asked->auth_lower, asked->auth_upper, asked->key_length, asked->key_cipher);
	if (asked->ssid_length == 0 || asked->ssid_length > sizeof(what->ssid)) {
		error = EINVAL;
		goto out;
	}
	what->ssid_length = (uint8_t)asked->ssid_length;
	memcpy(what->ssid, asked->ssid, asked->ssid_length);
	memcpy(what->bssid, asked->bssid, sizeof(what->bssid));
	if (asked->key_length == 0) {
		what->security = HAKIOS_STA_OPEN;
	} else if (asked->key_cipher == CIPHER_PASSPHRASE && asked->key_length >= 8 && asked->key_length <= 63) {
		what->security = HAKIOS_STA_WPA2_PSK;
		what->passphrase_length = (uint8_t)asked->key_length;
		memcpy(what->passphrase, asked->key, asked->key_length);
	} else if (asked->key_cipher == CIPHER_PMK && asked->key_length == sizeof(what->pmk)) {
		what->security = HAKIOS_STA_WPA2_PSK;
		memcpy(what->pmk, asked->key, sizeof(what->pmk));
	} else {
		error = EINVAL;
		goto out;
	}
	{
		clock_sec_t sec = 0;
		clock_usec_t usec = 0;

		clock_get_system_microtime(&sec, &usec);
		lck_mtx_lock(&apple80211_lock);
		join_result = 0xffff;
		join_requested_usec = (uint64_t)sec * 1000000ULL + (uint64_t)usec;
		join_requested = true;
		lck_mtx_unlock(&apple80211_lock);
	}
	error = hakios_sta_ask_join(what);
	if (error != 0) {
		lck_mtx_lock(&apple80211_lock);
		join_result = error == ETIMEDOUT ? 9 : error == EAUTH ? 21 : 2;
		join_requested = false;
		lck_mtx_unlock(&apple80211_lock);
	}
out:
	if (asked != NULL) {
		memset_s(asked, sizeof(*asked), 0, sizeof(*asked));
		kfree_data(asked, sizeof(*asked));
	}
	if (what != NULL) {
		memset_s(what, sizeof(*what), 0, sizeof(*what));
		kfree_data(what, sizeof(*what));
	}
	return error;
}

static int
set(const struct apple80211req *request, char *said, size_t said_size)
{
	switch (request->req_type) {
	case 5:                                 /* POWERSAVE */
		snprintf(said, said_size, " (powersave: %d)", request->req_val);
		return hakios_sta_ask_powersave(request->req_val != 0);
	case 20:
		return set_join(request, said, said_size);
	case 22:                                /* leave the network */
		return hakios_sta_ask_leave();
	case 19: {                              /* the radio's power */
		struct {
			uint32_t version, radios, state[4];
		} asked;
		int error;

		if (request->req_len < sizeof(asked) || (error = copyin(request->req_data, &asked, sizeof(asked))) != 0) {
			return request->req_len < sizeof(asked) ? EINVAL : error;
		}
		snprintf(said, said_size, " (power: %s)", asked.state[0] ? "on" : "off");
		return hakios_sta_ask_power(asked.state[0] != 0);
	}
	case 10:
		return set_scan(request, said, said_size);
	case 564: {                             /* Apple80211FilterMonitoringEvent (32-byte event mask) */
		struct hakios_sta_state *state;
		uint8_t mask[32];
		int error;

		if (request->req_len > 0) {
			if (request->req_len < sizeof(mask)) {
				return EINVAL;
			}
			error = copyin(request->req_data, mask, sizeof(mask));
			if (error != 0) {
				return error;
			}
			lck_mtx_lock(&apple80211_lock);
			memcpy(event_filter, mask, sizeof(event_filter));
			event_filter_set = true;
			lck_mtx_unlock(&apple80211_lock);
			snprintf(said, said_size, " (event filter: all=%u)", mask[0]);
		}
		state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);
		if (state != NULL) {
			hakios_sta_state(state);
			if (state->phase == HAKIOS_STA_JOINED) {
				int32_t rssi = state->bss.rssi != 0 ? state->bss.rssi : -55;
				struct apple80211_ssid_changed ssid = { .version = 1,
					.ssid_length = MIN(state->bss.ssid_length, sizeof(ssid.ssid)) };
				struct apple80211_bssid_changed bssid = { .version = 1 };
				struct apple80211_link_changed link = {
					.down = 0,
					.rssi = rssi,
					.snr = signal_to_noise(state->bss.rssi, state->bss.noise),
					.noise = (uint16_t)state->bss.noise,
				};
				struct apple80211_lqm_changed lqm = { .rssi_known = 1, .rssi = rssi };

				memcpy(ssid.ssid, state->bss.ssid, ssid.ssid_length);
				memcpy(bssid.bssid, state->bss.bssid, 6);
				post(EVENT_SSID_CHANGED, &ssid, sizeof(ssid));
				post(EVENT_BSSID_CHANGED, &bssid, sizeof(bssid));
				post(EVENT_LINK_CHANGED, &link, sizeof(link));
				post(EVENT_LQM_CHANGED, &lqm, sizeof(lqm));
			}
			kfree_data(state, sizeof(*state));
		}
		return 0;
	}
	case 25:
	case 51:
	case 87:
	case 383:
	case 471:
	case 473:
	case 481:
	case 483:
	case 485:
	case 512:
	case 539:
	case 542:
	case 543:
	case 544:
	case 545:
	case 547:
	case 548:
	case 572:
	case 582:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

/* ---- events -------------------------------------------------------------------------------------------- */

static bool
event_allowed(uint32_t code)
{
	bool allowed = true;

	lck_mtx_lock(&apple80211_lock);
	if (event_filter_set && event_filter[0] == 0) {
		uint32_t bit = code - 1;
		allowed = code != 0 && (bit >> 3) < sizeof(event_filter) - 1 &&
		    (event_filter[1 + (bit >> 3)] & (1u << (bit & 7))) != 0;
	}
	lck_mtx_unlock(&apple80211_lock);
	return allowed;
}

static void
post(uint32_t code, const void *data, uint32_t length)
{
	struct kev_msg message = { .vendor_code = KEV_VENDOR_APPLE, .kev_class = KEV_IEEE80211_CLASS, .kev_subclass = 1,
		                   .event_code = code };
	char name[16];

	if (!event_allowed(code)) {
		return;
	}
	memcpy(name, interface_name, sizeof(name));
	message.dv[0].data_length = sizeof(name);
	message.dv[0].data_ptr = name;
	if (length != 0) {
		message.dv[1].data_length = length;
		message.dv[1].data_ptr = __DECONST(void *, data);
	}
	int error = kev_post_msg(&message);
	if (error != 0) {
		printf("apple80211: kev_post_msg(code %u, %u bytes) error %d\n", code, length, error);
	}
}

static void
post_lqm(int16_t rssi)
{
	static clock_sec_t last_sec;
	clock_sec_t sec = 0;
	clock_usec_t usec = 0;
	struct apple80211_lqm_changed lqm = { .rssi_known = 1, .rssi = rssi != 0 ? rssi : -55 };

	clock_get_system_microtime(&sec, &usec);
	lck_mtx_lock(&apple80211_lock);
	if (last_sec != 0 && sec == last_sec) {
		lck_mtx_unlock(&apple80211_lock);
		return;
	}
	last_sec = sec;
	lck_mtx_unlock(&apple80211_lock);
	post(EVENT_LQM_CHANGED, &lqm, sizeof(lqm));
}

/* What the station side says has happened (bsd/dev/hakios_sta.c calls this, on its thread or the station's). */
void
hakios_apple80211_event(enum hakios_sta_event event, int status)
{
	static unsigned said;

	if (said < 200) {
		said++;
		printf("apple80211: the station says: %s, %d\n", event == HAKIOS_STA_POWER ? "power" : event == HAKIOS_STA_SCAN_DONE ?
		    "a scan is over" : event == HAKIOS_STA_JOIN_DONE ? "a join is over" : "the link", status);
	}
	switch (event) {
	case HAKIOS_STA_POWER: {
		struct apple80211_power_changed power = { .version = 1, .state = status == 1 ? 1 : 0 };

		post(EVENT_POWER_CHANGED, &power, sizeof(power));
		break;
	}
	case HAKIOS_STA_SCAN_DONE:
		lck_mtx_lock(&apple80211_lock);
		bzero(result_readers, sizeof(result_readers));
		lck_mtx_unlock(&apple80211_lock);
		post(EVENT_SCAN_DONE, NULL, 0);
		break;
	case HAKIOS_STA_JOIN_DONE: {
		struct apple80211_assoc_done done = { 0 };
		uint64_t requested_usec;
		bool requested;

		lck_mtx_lock(&apple80211_lock);
		join_result = status == 0 ? 1 : status == EAUTH ? 21 : status == ETIMEDOUT ? 9 : 2;
		done.status = join_result;
		done.result = join_result;
		done.flags = 1;
		requested = join_requested;
		requested_usec = join_requested_usec;
		join_requested = false;
		lck_mtx_unlock(&apple80211_lock);
		if (requested) {
			/* IO80211 _performAssociation records [x27,#0x158] after set 20 returns; delay instant hits so _eventRead keeps EVENT_ASSOC_DONE. */
			clock_sec_t sec = 0;
			clock_usec_t usec = 0;
			uint64_t now_usec;

			clock_get_system_microtime(&sec, &usec);
			now_usec = (uint64_t)sec * 1000000ULL + (uint64_t)usec;
			if (now_usec >= requested_usec && now_usec - requested_usec < 20000ULL) {
				delay_for_interval(20, NSEC_PER_MSEC);
			}
		}
		post(EVENT_ASSOC_DONE, &done, sizeof(done));
		break;
	}
	case HAKIOS_STA_LINK: {
		struct apple80211_link_changed link = { .down = status != 1, .involuntary = status != 1 && status != 0,
			                                .reason = status != 1 && status != 0 ? 4 : 0,      /* (4: gone, not asked) */
		};
		struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);

		struct apple80211_ssid_changed ssid = { .version = 1 };
		struct apple80211_bssid_changed bssid = { .version = 1 };

		if (state != NULL) {
			hakios_sta_state(state);
			link.rssi = status == 1 ? (state->bss.rssi != 0 ? state->bss.rssi : -55) : 0;
			if (status == 1) {
				link.noise = (uint16_t)state->bss.noise;
				link.snr = signal_to_noise(state->bss.rssi, state->bss.noise);
				ssid.ssid_length = MIN(state->bss.ssid_length, sizeof(ssid.ssid));
				memcpy(ssid.ssid, state->bss.ssid, ssid.ssid_length);
				memcpy(bssid.bssid, state->bss.bssid, 6);
			}
			kfree_data(state, sizeof(*state));
		} else if (status == 1) {
			link.rssi = -55;
		}
		post(EVENT_SSID_CHANGED, &ssid, sizeof(ssid));
		post(EVENT_BSSID_CHANGED, &bssid, sizeof(bssid));
		post(EVENT_LINK_CHANGED, &link, sizeof(link));
		if (status == 1) {
			struct apple80211_lqm_changed lqm = { .rssi_known = 1, .rssi = link.rssi };

			post(EVENT_LQM_CHANGED, &lqm, sizeof(lqm));
		}
		break;
	}
	}
}

/* ---- the requests as they arrive --------------------------------------------------------------------- */

/*
 * How often each kind of request came and how it fared: said when the run ends, because the
 * lines said along the way can be lost with the middle of a long log.
 * Reserve the first entry for ASSOCIATE so a late join still counts when the table is full.
 * A zero count means no main-interface set 20 reached note(), even if the station rejoined on its own.
 */
static struct {
	int32_t type;
	bool set;
	unsigned times, answered;
	int last_error;
} kinds[1 + 96] = { { .type = 20, .set = true } };
static unsigned kind_count = 1;

static void
note(const struct apple80211req *request, bool is_set, int error)
{
	unsigned i;

	lck_mtx_lock(&apple80211_lock);
	for (i = 0; i < kind_count && !(kinds[i].type == request->req_type && kinds[i].set == is_set); i++) {
	}
	if (i < sizeof(kinds) / sizeof(kinds[0])) {
		if (i == kind_count) {
			kinds[kind_count++] = (typeof(kinds[0])) { .type = request->req_type, .set = is_set };
		}
		kinds[i].times++;
		kinds[i].answered += error == 0;
		kinds[i].last_error = error != 0 ? error : kinds[i].last_error;
	}
	lck_mtx_unlock(&apple80211_lock);
}

void
hakios_apple80211_summary(void)
{
	static bool said;

	if (said) {
		return;
	}
	said = true;
	for (unsigned i = 0; i < kind_count; i++) {
		printf("apple80211: in this run: %s %d (%s) %u times, answered %u times%s", kinds[i].set ? "set" : "get", kinds[i].type,
		    type_name(kinds[i].type), kinds[i].times, kinds[i].answered, kinds[i].last_error == 0 ? "\n" : "");
		if (kinds[i].last_error != 0) {
			printf("; the last refusal: %d%s\n", kinds[i].last_error, kinds[i].last_error == EOPNOTSUPP ? " (not built)" : "");
		}
	}
}

/* An Apple80211 request for the radio's interface, from the process that is running now. */
errno_t
hakios_apple80211_ioctl(u_long command, void *data, bool awdl)
{
	static unsigned said;
	struct apple80211req *request = data;
	char who[32] = "?", what[200] = "";
	bool is_set = command == SIOCSA80211;
	int error;

	if (command != SIOCSA80211 && command != SIOCGA80211) {
		return EOPNOTSUPP;
	}
	proc_selfname(who, sizeof(who));
	if (awdl) {
		/* A virtual interface must never proxy a join or power request to en0. */
		error = EOPNOTSUPP;
		if (!is_set && request->req_type == 96) {
			uint32_t role = 6;
			request->req_val = (int32_t)role;
			error = give(request, &role, sizeof(role));
		} else if (!is_set && request->req_type == 97) {
			static const char parent[16] = "en0";
			error = request->req_len < 4 ? EINVAL : give(request, parent, sizeof(parent));
		} else if (!is_set && request->req_type == 117) {
			uint32_t sync[3] = { 1, 0, HakiosAWDLRole() != 0 };
			request->req_val = (int32_t)sync[2];
			error = give(request, sync, sizeof(sync));
		} else if (!is_set && request->req_type == 134) {
			uint32_t state[6] = { 1, HakiosAWDLRole() };
			request->req_val = (int32_t)state[1];
			error = give(request, state, sizeof(state));
		} else if (is_set && request->req_type == 120) {
			error = hakios_awdl_services(request->req_data, request->req_len);
		} else if (is_set && request->req_type == 415) {
			error = hakios_awdl_presence(request->req_data, request->req_len);
		} else if (!is_set && (request->req_type == 12 || request->req_type == 19)) {
			error = get(request);
		}
		strlcpy(what, " on awdl0", sizeof(what));
	} else {
		error = is_set ? set(request, what, sizeof(what)) : get(request);
		note(request, is_set, error);
	}
	/* (a request that is repeated for ever is said a few hundred times) */
	if (said < 800) {
		said++;
		printf("apple80211: %s %s %d (%s), value %d, %u bytes%s: %s", who, is_set ? "sets" : "gets", request->req_type,
		    type_name(request->req_type), request->req_val, request->req_len, what, error == 0 ? "answered\n" : error ==
		    EOPNOTSUPP ? "REFUSED\n" : "");
		if (error != 0 && error != EOPNOTSUPP) {
			printf("error %d\n", error);
		}
	}
	return error;
}
