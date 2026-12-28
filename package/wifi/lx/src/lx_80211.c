/* Part of lx_80211.c is included below to keep each source file within the line limit. */
/*
 * Where the driver meets 802.11 itself: under Linux that is mac80211 and cfg80211, under FreeBSD
 * LinuxKPI's stand-in for them on top of net80211, and here it is ours -- the functions that
 * LinuxKPI's headers (net/mac80211.h, net/cfg80211.h) declare under linuxkpi_ names, as far as
 * the driver calls them, and a station: the layer that asks the driver for things, in
 * mac80211's order (FreeBSD's linux_80211.c shows it).
 *
 * What is here: the radio as the driver describes it when it registers; the regulatory domain
 * the driver hands over, applied to the radio's channels the way cfg80211 applies it; one
 * interface in station mode; a scan of every channel the domain allows; and the joining of one
 * network that is protected with WPA2 and a passphrase -- found by its name, authenticated to
 * (open system), associated with, the keys agreed in the four-way handshake (lx_wpa.c) and
 * given to the driver --, after which Ethernet frames pass between the kernel and the driver
 * (the firmware puts them into 802.11 and ciphers them: the driver's "frame mode" Ethernet).
 *
 * What is not: more than one network, roaming, power saving, 40 MHz and wider channels, HE,
 * protected management frames, and the check of the packet numbers of the group's frames that
 * the driver leaves to this layer.
 *
 * On the phone, 13 October, this scans -- 26 channels in 4.1 s, the access points around heard
 * with their channels and strengths -- and joins: the handshake is through 130 ms after the
 * association, and Darwin has the network (drivers/wifi/hakios.wifi.c, step_driver(), has the
 * account). What is said of other people's networks names them: it is for the log of the run.
 * The name of the network to join and its passphrase are never said, only their lengths.
 */
#include <linux/kernel.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>
#include <net/mac80211.h>

#include <lx_os.h>
#include "lx.h"
#include "lx_wpa.h"
#include "nw_awdl_proto.h"
#include "lx_awdl_pace.h"

int linuxkpi_debug_80211;			/* (which of the headers' own remarks are printed: none) */

#define HEARD_MOST	128
#define ELEMENTS_MOST	HAKIOS_STA_ELEMENTS_MOST

/* A network, as its beacons describe it. */
struct lx_heard {
	uint8_t sender[ETH_ALEN];		/* the access point's address (BSSID) */
	uint8_t name[32], name_length;
	uint16_t frequency;			/* MHz, of the channel it was heard on at its strongest */
	uint8_t says_channel;			/* the channel it says it is on (0: it does not say) */
	int8_t signal;				/* dBm, the strongest */
	uint16_t capability, interval;
	bool protected;				/* it announces WPA2 or later (an RSN element) */
	unsigned times;
	unsigned long long last;		/* when it was last heard: nanoseconds */
	uint16_t elements_length;		/* all it says of itself, as last heard (nothing, if that was too much to keep) */
	uint8_t elements[ELEMENTS_MOST];
};

/* The access point of the wanted network that was heard best, with all it says of itself. */
struct lx_target {
	bool found;
	uint8_t address[ETH_ALEN];
	uint16_t frequency, capability, interval;
	int8_t signal;
	unsigned elements_length;
	uint8_t elements[ELEMENTS_MOST];
};

/* What a management frame from the access point has answered (join() waits for these). */
enum { ANSWER_NONE, ANSWER_AUTHENTICATED, ANSWER_ASSOCIATED, ANSWER_REFUSED, ANSWER_GONE };

/* A radio: what stands behind the driver's "hw" and "wiphy". There is one. */
struct lx_radio {
	void *memory;				/* all of this was allocated as one piece, which begins here */
	struct wiphy *wiphy;
	struct ieee80211_hw hw;
	const struct ieee80211_ops *ops;
	bool registered;
	bool kept;				/* the channels' flags and powers as the driver set them have been put by */
	int applying;				/* a regulatory domain is being applied to the channels right now */
	struct workqueue_struct *work;		/* for what the driver has "the stack" run for it */
	struct linuxkpi_ieee80211_regdomain *regd;
	struct ieee80211_vif *vif;		/* the one interface, while it is up */
	void *vif_memory;
	bool started;

	/* a scan */
	volatile int scan;			/* 0: none, 1: running, 2: over, 3: given up by the driver */
	unsigned frames, others;		/* received in all, and of them neither beacon nor probe response */
	unsigned heard_count, heard_lost;
	struct lx_heard heard[HEARD_MOST];
	uint8_t want[32], want_length;		/* the name of the network that is wanted ... */
	uint8_t want_bssid[6];			/* ... and, if not all zero, the access point of that name that is wanted */
	bool target_fixed;			/* the join has chosen: heard() leaves `target` as it is */
	unsigned width;				/* MHz of the channel joined: 20, or with wifi_wide=1 what the access point offers */
	struct lx_target target;		/* ... and the best of it */

	/* the network joined */
	struct ieee80211_sta *sta;		/* its access point, as the driver knows it */
	void *sta_memory;
	struct ieee80211_chanctx_conf *channel;
	struct cfg80211_bss bss;		/* what the driver may ask of the access point's beacon */
	struct cfg80211_bss_ies bss_elements;
	volatile int answer;
	uint16_t answer_status, aid;
	unsigned answer_length;
	uint8_t answer_elements[ELEMENTS_MOST];	/* of the association response */
	uint8_t rsn[24];			/* our RSN element, as the association request has it */
	struct lx_wpa wpa;
	volatile int handshake;			/* the last thing lx_wpa_message() said */
	const char *handshake_why;
	struct work_struct group_work;		/* a new group key, later on */
	/* block ack: the access point's requests to send us frames in aggregates, by traffic class (TID) */
	struct work_struct ba_work;
	volatile uint8_t ba_asked;		/* TIDs with a request (ADDBA or DELBA) not yet dealt with */
	struct {
		bool start;			/* ADDBA (else DELBA) */
		bool active;			/* the driver takes aggregates of it */
		bool amsdu;
		uint8_t token;
		uint16_t ssn, size, timeout;
	} ba[8];
	unsigned ba_sessions, ba_refused;
	struct ieee80211_key_conf *pairwise_key, *group_key;
	volatile bool joined;			/* keys set: frames pass */
	volatile bool joining;
	int reached;				/* how far the access point has come as the driver's station (IEEE80211_STA_...) */
	int8_t signal;				/* dBm, of the last beacon of the network joined */
	int last_error;
	unsigned sent, sent_lost, received, received_group, eapol, rekeys;
	unsigned long long joined_at;		/* nanoseconds */

	/* what boundary_measure() goes by: counted up by whoever sends and receives, each number by one side only */
	struct lx_counts {
		uint32_t tx, tx_failed, tx_retries, rx, beacons;
		uint64_t time, busy, busy_self;	/* the channel's, as the firmware counts them (ms) */
		unsigned long long at;		/* nanoseconds */
	} counts, counted;			/* now, and at the last measurement */
	uint32_t rx_rate;			/* of the last data frame: encoding, width, guard interval, streams, index; a byte (4 bits) each */
	uint32_t tx_kbps;
	int16_t noise;				/* dBm, on the channel joined; 0: not known */
	uint32_t cycles, busy_cycles;		/* the firmware's counters as last read */
	uint64_t survey_time;
	uint64_t airtime;			/* microseconds of frames between us and the access point */
	bool beacons_come;			/* the firmware lets the access point's beacons through */

	/* AWDL (lx_awdl.inc) */
	struct lx_awdl *awdl;			/* the window open right now on another channel, or NULL */
	struct nw_awdl_proto *awdl_proto;	/* who is around, and the time all keep */
	struct lx_awdl_pace awdl_pace;
};

static struct lx_radio *the_radio;
static const uint8_t no_network[ETH_ALEN];	/* the address of the network an interface has joined, while it has joined none */

static struct lx_radio *
radio_of(struct ieee80211_hw *hw)
{
	return (__containerof(hw, struct lx_radio, hw));
}

/* ---- the radio, as the driver makes and registers it -------------------------------------------- */

struct ieee80211_hw *
linuxkpi_ieee80211_alloc_hw(size_t private, const struct ieee80211_ops *ops)
{
	size_t ours = roundup2(sizeof(struct lx_radio), 64);
	uint8_t *memory = kzalloc(64 + offsetof(struct wiphy, priv) + ours + private, GFP_KERNEL);
	struct lx_radio *radio;
	struct wiphy *wiphy;

	if (memory == NULL) {
		return (NULL);
	}
	wiphy = (struct wiphy *)roundup2((uintptr_t)memory, 64);
	radio = (struct lx_radio *)wiphy->priv;
	radio->memory = memory;
	radio->wiphy = wiphy;
	radio->ops = ops;
	radio->hw.wiphy = wiphy;
	radio->hw.priv = (uint8_t *)radio + ours;
	radio->work = alloc_ordered_workqueue("wifi-80211", 0);
	mutex_init(&wiphy->mtx);
	return (&radio->hw);
}

struct ieee80211_hw *
linuxkpi_wiphy_to_ieee80211_hw(struct wiphy *wiphy)
{
	return (&((struct lx_radio *)wiphy->priv)->hw);
}

void
linuxkpi_set_ieee80211_dev(struct ieee80211_hw *hw)
{
}

int
linuxkpi_80211_wiphy_register(struct wiphy *wiphy)
{
	return (0);
}

/* What the radio can do, as the elements 802.11 frames carry (45, 191 and 255/35), for the requests that ask for them. */
static void
tell_capabilities(const struct ieee80211_supported_band *band)
{
	uint8_t ht[28] = { 45, 26 }, vht[14] = { 191, 12 }, he_mac[6] = { 0 }, he_phy[11] = { 0 }, he_mcs[8] = { 0 };

	if (band == NULL) {
		return;
	}
	memcpy(ht + 2, &band->ht_cap.cap, 2);
	ht[4] = (uint8_t)(band->ht_cap.ampdu_factor | band->ht_cap.ampdu_density << 2);
	memcpy(ht + 5, &band->ht_cap.mcs, 16);
	memcpy(vht + 2, &band->vht_cap.cap, 4);
	memcpy(vht + 6, &band->vht_cap.vht_mcs, 8);
	for (int i = 0; i < band->n_iftype_data; i++) {
		const struct ieee80211_sband_iftype_data *data = &band->iftype_data[i];

		if ((data->types_mask & BIT(NL80211_IFTYPE_STATION)) && data->he_cap.has_he) {
			memcpy(he_mac, data->he_cap.he_cap_elem.mac_cap_info, sizeof(he_mac));
			memcpy(he_phy, data->he_cap.he_cap_elem.phy_cap_info, sizeof(he_phy));
			memcpy(he_mcs, &data->he_cap.he_mcs_nss_supp, sizeof(he_mcs));
		}
	}
	lx_os_capabilities(ht, vht, he_mac, he_phy, he_mcs);
}

/* ieee80211_register_hw(): the driver has described its radio, and from here on may be asked for things. */
int
linuxkpi_ieee80211_ifattach(struct ieee80211_hw *hw)
{
	struct lx_radio *radio = radio_of(hw);
	char bands[96] = "";

	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		if (hw->wiphy->bands[band] != NULL) {
			snprintf(bands + strlen(bands), sizeof(bands) - strlen(bands), " %d in band %u,", hw->wiphy->bands[band]->n_channels,
			    band);
		}
	}
	printf("lx: the driver registers a radio: channels:%s (0: 2.4 GHz, 1: 5 GHz, 3: 6 GHz); %s; up to %d names and %u "
	    "bytes of extras in a scan\n", bands, is_zero_ether_addr(hw->wiphy->perm_addr) ? "IT HAS NO ADDRESS" :
	    "it has an address", hw->wiphy->max_scan_ssids, hw->wiphy->max_scan_ie_len);
	tell_capabilities(hw->wiphy->bands[NL80211_BAND_5GHZ]);
	radio->registered = true;
	the_radio = radio;
	return (0);
}

/* The driver takes its radio back, and frees the channels next: nobody may be at them when this returns. */
void
linuxkpi_ieee80211_unregister_hw(struct ieee80211_hw *hw)
{
	struct lx_radio *radio = radio_of(hw);

	lx_os_lock();
	radio->registered = false;
	while (radio->applying != 0) {
		lx_os_sleep(&radio->applying, 5 * 1000000ull);
	}
	if (the_radio == radio) {
		the_radio = NULL;
	}
	lx_os_unlock();
}

void
linuxkpi_ieee80211_iffree(struct ieee80211_hw *hw)
{
	struct lx_radio *radio = radio_of(hw);

	if (radio->work != NULL) {
		destroy_workqueue(radio->work);
		radio->work = NULL;
	}
}

void
linuxkpi_wiphy_free(struct wiphy *wiphy)
{
	struct lx_radio *radio = (struct lx_radio *)wiphy->priv;

	kfree(radio->regd);
	kfree(radio->memory);
}

/* ---- the regulatory domain ------------------------------------------------------------------------ */

/*
 * What cfg80211 does with a domain (Linux: net/wireless/reg.c, handle_channel()): a channel
 * may be used if a rule covers its 20 MHz, and takes the rule's limits; otherwise it is
 * disabled. The driver reads the result off the channels when it tells the firmware which it
 * may use (reg.c: ath11k_reg_update_chan_list()), and so does the scan below.
 */
static void
regd_apply(struct lx_radio *radio)
{
	const struct linuxkpi_ieee80211_regdomain *regd = radio->regd;
	char said[160] = "";

	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *has = radio->wiphy->bands[band];
		int allowed = 0;

		for (int i = 0; has != NULL && i < has->n_channels; i++) {
			struct linuxkpi_ieee80211_channel *channel = &has->channels[i];
			const struct ieee80211_reg_rule *rule = NULL;

			if (!radio->kept) {
				channel->orig_flags = channel->flags;
				channel->orig_mpwr = channel->max_power;
			}
			for (int r = 0; r < regd->n_reg_rules && rule == NULL; r++) {
				if (regd->reg_rules[r].freq_range.start_freq_khz <= ((int)channel->center_freq - 10) * 1000 &&
				    regd->reg_rules[r].freq_range.end_freq_khz >= ((int)channel->center_freq + 10) * 1000) {
					rule = &regd->reg_rules[r];
				}
			}
			channel->flags = channel->orig_flags & ~(IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR);
			if (rule == NULL) {
				channel->flags |= IEEE80211_CHAN_DISABLED;
				continue;
			}
			if (rule->flags & NL80211_RRF_NO_IR) {
				channel->flags |= IEEE80211_CHAN_NO_IR;
			}
			if (rule->flags & NL80211_RRF_DFS) {
				channel->flags |= IEEE80211_CHAN_RADAR;
			}
			channel->max_reg_power = rule->power_rule.max_eirp / 100;	/* (hundredths of a dBm) */
			channel->max_antenna_gain = rule->power_rule.max_antenna_gain / 100;
			channel->max_power = channel->orig_mpwr != 0 && channel->orig_mpwr < channel->max_reg_power ?
			    channel->orig_mpwr : channel->max_reg_power;
			allowed++;
		}
		if (has != NULL) {
			snprintf(said + strlen(said), sizeof(said) - strlen(said), " %d of %d in band %u,", allowed, has->n_channels, band);
		}
	}
	radio->kept = true;
	printf("lx: the regulatory domain \"%c%c\" (%d rules) allows the radio's channels:%s\n", regd->alpha2[0], regd->alpha2[1],
	    regd->n_reg_rules, said);
}

/*
 * The driver's domain for its radio (which it has from the firmware). It keeps its own copy and
 * may free it. The driver calls this from work of its own, one call at a time, and may be
 * waiting for that work to end while it holds the radio's lock: so that lock is not taken here.
 * A domain that comes when the radio is no longer registered is not applied (the firmware sends
 * one whenever the country changes, also while the driver is on its way down).
 */
int
linuxkpi_regulatory_set_wiphy_regd_sync(struct wiphy *wiphy, struct linuxkpi_ieee80211_regdomain *regd)
{
	struct lx_radio *radio = (struct lx_radio *)wiphy->priv;
	struct linuxkpi_ieee80211_regdomain *copy, *old;
	size_t size;

	if (regd == NULL) {
		return (-EINVAL);
	}
	size = sizeof(*regd) + regd->n_reg_rules * sizeof(regd->reg_rules[0]);
	copy = kmalloc(size, GFP_KERNEL);
	if (copy == NULL) {
		return (-ENOMEM);
	}
	memcpy(copy, regd, size);
	lx_os_lock();
	if (!radio->registered) {
		lx_os_unlock();
		kfree(copy);
		return (-ENODEV);
	}
	radio->applying++;
	lx_os_unlock();
	old = radio->regd;
	radio->regd = copy;
	wiphy->regd = copy;
	regd_apply(radio);
	lx_os_lock();
	radio->applying--;
	lx_os_wakeup(&radio->applying);
	lx_os_unlock();
	kfree(old);
	return (0);
}

/* IEEE 802.11-2020, Annex E: a channel's centre, in MHz */
uint32_t
linuxkpi_ieee80211_channel_to_frequency(uint32_t channel, enum nl80211_band band)
{
	switch (band) {
	case NL80211_BAND_2GHZ:
		return (channel == 14 ? 2484 : 2407 + 5 * channel);
	case NL80211_BAND_5GHZ:
		return (channel >= 182 && channel <= 196 ? 4000 + 5 * channel : 5000 + 5 * channel);
	case NL80211_BAND_6GHZ:
		return (channel == 2 ? 5935 : 5950 + 5 * channel);
	default:
		return (0);
	}
}

static unsigned
channel_of(unsigned frequency)
{
	return (frequency == 2484 ? 14 : frequency < 2484 ? (frequency - 2407) / 5 : frequency < 5950 ? (frequency - 5000) / 5 :
	       (frequency - 5950) / 5);
}

uint32_t
linuxkpi_ieee80211_frequency_to_channel(uint32_t frequency, uint32_t flags)
{
	return (channel_of(frequency));
}

/* The channel of that frequency among those the radio was registered with. */
struct linuxkpi_ieee80211_channel *
linuxkpi_ieee80211_get_channel(struct wiphy *wiphy, uint32_t frequency)
{
	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *has = wiphy->bands[band];

		for (int i = 0; has != NULL && i < has->n_channels; i++) {
			if (has->channels[i].center_freq == frequency) {
				return (&has->channels[i]);
			}
		}
	}
	return (NULL);
}

/* ---- what the driver has the layer above do for it ------------------------------------------------- */

void
linuxkpi_ieee80211_queue_work(struct ieee80211_hw *hw, struct work_struct *work)
{
	queue_work(radio_of(hw)->work, work);
}

void
linuxkpi_ieee80211_queue_delayed_work(struct ieee80211_hw *hw, struct delayed_work *work, int delay)
{
	queue_delayed_work(radio_of(hw)->work, work, delay);
}

/* (flags: all interfaces, or those that are up; here the one there is is up for as long as it is there) */
void
linuxkpi_ieee80211_iterate_interfaces(struct ieee80211_hw *hw, enum ieee80211_iface_iter flags,
    void (*function)(void *, uint8_t *, struct ieee80211_vif *), void *argument)
{
	struct ieee80211_vif *vif = radio_of(hw)->vif;

	if (vif != NULL) {
		function(argument, vif->addr, vif);
	}
}

/* (no network has been joined: there are no stations and no channel is held) */
void
linuxkpi_ieee80211_iterate_stations_atomic(struct ieee80211_hw *hw, void (*function)(void *, struct ieee80211_sta *), void *argument)
{
}

void
linuxkpi_ieee80211_iterate_chan_contexts(struct ieee80211_hw *hw,
    void (*function)(struct ieee80211_hw *, struct ieee80211_chanctx_conf *, void *), void *argument)
{
}

/* The one station there can be: the access point of the network being joined. */
struct ieee80211_sta *
linuxkpi_ieee80211_find_sta(struct ieee80211_vif *vif, const u8 *address)
{
	struct lx_radio *radio = the_radio;

	return (radio != NULL && radio->sta != NULL && memcmp(radio->sta->addr, address, ETH_ALEN) == 0 ? radio->sta : NULL);
}

struct ieee80211_sta *
linuxkpi_ieee80211_find_sta_by_ifaddr(struct ieee80211_hw *hw, const uint8_t *address, const uint8_t *own)
{
	struct lx_radio *radio = radio_of(hw);

	return (radio->sta != NULL && memcmp(radio->sta->addr, address, ETH_ALEN) == 0 ? radio->sta : NULL);
}

/*
 * What a scan has learnt of an access point. The driver asks this of the one it is associating
 * with, to see whether that announces RSN: it then tells the firmware to let nothing but the
 * handshake through until the keys are set (mac.c: ath11k_peer_assoc_h_crypto()).
 */
struct cfg80211_bss *
linuxkpi_cfg80211_get_bss(struct wiphy *wiphy, struct linuxkpi_ieee80211_channel *channel, const uint8_t *bssid,
    const uint8_t *ssid, size_t ssid_length, enum ieee80211_bss_type type, enum ieee80211_privacy privacy)
{
	struct lx_radio *radio = (struct lx_radio *)wiphy->priv;

	if (!radio->target.found || bssid == NULL || memcmp(radio->target.address, bssid, ETH_ALEN) != 0) {
		return (NULL);
	}
	radio->bss_elements.data = radio->target.elements;
	radio->bss_elements.len = radio->target.elements_length;
	radio->bss.ies = radio->bss.beacon_ies = &radio->bss_elements;
	radio->bss.signal = radio->target.signal * 100;
	return (&radio->bss);
}

void
linuxkpi_cfg80211_put_bss(struct wiphy *wiphy, struct cfg80211_bss *bss)
{
}

/* (nothing is queued for sending: there is nothing to wake, and nothing sent to account for) */
void
linuxkpi_ieee80211_wake_queues(struct ieee80211_hw *hw)
{
}

void
linuxkpi_ieee80211_stop_queues(struct ieee80211_hw *hw)
{
}

void
linuxkpi_ieee80211_handle_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *queue)
{
}

void
linuxkpi_ieee80211_tx_status(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	dev_kfree_skb_any(skb);
}

void
linuxkpi_ieee80211_tx_status_ext(struct ieee80211_hw *hw, struct ieee80211_tx_status *status)
{
	struct lx_radio *radio = radio_of(hw);

	/* the handshake's messages are the first data frames of a connection: whether they arrive says whether data does */
	if (radio != NULL && radio->sta != NULL && !radio->joined && status->info != NULL) {
		lx_tell("lx: a frame of ours was %s\n", status->info->flags & IEEE80211_TX_STAT_ACK ? "ACKNOWLEDGED by the access point" :
		    "NOT ACKNOWLEDGED");
	}
	if (radio != NULL && radio->joined && status->info != NULL) {
		radio->counts.tx++;
		radio->counts.tx_failed += !(status->info->flags & IEEE80211_TX_STAT_ACK);
		radio->counts.tx_retries += status->n_rates != 0 && status->rates[0].try_count > 1 ? status->rates[0].try_count - 1 : 0;
	}
	if (status->skb != NULL) {
		dev_kfree_skb_any(status->skb);
	}
}

void
linuxkpi_ieee80211_free_txskb(struct ieee80211_hw *hw, struct sk_buff *skb, int status)
{
	struct lx_radio *radio = radio_of(hw);

	if (radio != NULL && radio->sta != NULL && !radio->joined) {
		lx_tell("lx: A FRAME OF OURS IS DROPPED BY THE DRIVER (%d), the radio did not send it\n", status);
	}
	dev_kfree_skb_any(skb);
}

void
linuxkpi_ieee80211_beacon_loss(struct ieee80211_vif *vif)
{
	printf("lx: the driver reports beacons lost\n");
}

void
linuxkpi_ieee80211_connection_loss(struct ieee80211_vif *vif)
{
	printf("lx: the driver reports the connection lost\n");
}

/* (the driver's recovery after its firmware has died, which nothing here goes through) */
void
linuxkpi_ieee80211_restart_hw(struct ieee80211_hw *hw)
{
}

/* ---- elements --------------------------------------------------------------------------------------- */

/* The element of that number among `length` bytes of elements (number, length, contents; one after another), or NULL. */
static const uint8_t *
element(const uint8_t *elements, unsigned length, unsigned number)
{
	for (unsigned at = 0; at + 2 <= length && at + 2 + elements[at + 1] <= length; at += 2 + elements[at + 1]) {
		if (elements[at] == number) {
			return (elements + at);
		}
	}
	return (NULL);
}

/* A vendor's element (221) that begins with these four bytes. */
static const uint8_t *
vendor_element(const uint8_t *elements, unsigned length, const uint8_t *begins)
{
	for (unsigned at = 0; at + 2 <= length && at + 2 + elements[at + 1] <= length; at += 2 + elements[at + 1]) {
		if (elements[at] == 221 && elements[at + 1] >= 4 && memcmp(elements + at + 2, begins, 4) == 0) {
			return (elements + at);
		}
	}
	return (NULL);
}

static const uint8_t wmm[4] = { 0x00, 0x50, 0xf2, 0x02 };	/* Microsoft's, which is how WMM is announced */

/* ---- what the radio hears -------------------------------------------------------------------------- */

/*
 * A beacon or an answer to a probe (IEEE 802.11-2020, 9.3.3): after the 24 bytes every
 * management frame begins with -- the sender's network is the third address -- a time stamp, the
 * beacon interval, the capabilities, and then elements, of which the name (0), the channel the
 * sender says it is on (3) and whether it announces RSN (48) are taken. Of the network that is
 * wanted, the access point heard best is kept whole.
 */
static void
heard(struct lx_radio *radio, const uint8_t *frame, unsigned length, unsigned frequency, int signal)
{
	struct lx_heard *network = NULL;
	const uint8_t *elements = frame + 36, *name = element(elements, length - 36, 0);

	lx_os_lock();
	if (name != NULL && radio->want_length != 0 && name[1] == radio->want_length &&
	    memcmp(name + 2, radio->want, radio->want_length) == 0 && (!radio->target.found || signal > radio->target.signal) &&
	    length - 36 <= ELEMENTS_MOST && radio->sta == NULL && !radio->target_fixed &&
	    (is_zero_ether_addr(radio->want_bssid) || memcmp(radio->want_bssid, frame + 16, ETH_ALEN) == 0)) {
		/*
		 * (Only the access point that was asked for, if one was, and only until the join has chosen: a stronger beacon of
		 * the same name must not replace the address, capability and elements of the one the join is made with.)
		 */
		radio->target.found = true;
		memcpy(radio->target.address, frame + 16, ETH_ALEN);
		radio->target.frequency = (uint16_t)frequency;
		radio->target.interval = (uint16_t)(frame[32] | frame[33] << 8);
		radio->target.capability = (uint16_t)(frame[34] | frame[35] << 8);
		radio->target.signal = (int8_t)signal;
		radio->target.elements_length = length - 36;
		memcpy(radio->target.elements, elements, length - 36);
	}
	for (unsigned i = 0; i < radio->heard_count && network == NULL; i++) {
		if (memcmp(radio->heard[i].sender, frame + 16, ETH_ALEN) == 0) {
			network = &radio->heard[i];
		}
	}
	if (network == NULL) {
		if (radio->heard_count == HEARD_MOST) {
			radio->heard_lost++;
			lx_os_unlock();
			return;
		}
		network = &radio->heard[radio->heard_count++];
		bzero(network, sizeof(*network));
		memcpy(network->sender, frame + 16, ETH_ALEN);
		network->signal = -128;
	}
	network->times++;
	network->last = lx_os_nanoseconds();
	network->interval = (uint16_t)(frame[32] | frame[33] << 8);
	network->capability = (uint16_t)(frame[34] | frame[35] << 8);
	if (length - 36 <= ELEMENTS_MOST) {
		network->elements_length = (uint16_t)(length - 36);
		memcpy(network->elements, elements, length - 36);
	}
	if (radio->sta != NULL && memcmp(radio->target.address, frame + 16, ETH_ALEN) == 0) {
		radio->signal = (int8_t)signal;
		radio->counts.beacons += frame[0] == 0x80;
	}
	if (signal > network->signal) {
		network->signal = (int8_t)signal;
		network->frequency = (uint16_t)frequency;
	}
	if (name != NULL && name[1] <= sizeof(network->name) && (name[1] != 0 || network->name_length == 0)) {
		network->name_length = name[1];
		memcpy(network->name, name + 2, name[1]);
	}
	if (element(elements, length - 36, 3) != NULL && element(elements, length - 36, 3)[1] == 1) {
		network->says_channel = element(elements, length - 36, 3)[2];
	}
	network->protected = element(elements, length - 36, 48) != NULL;
	lx_os_unlock();
}

/* The driver's word that the scan it was asked for is over. */
void
linuxkpi_ieee80211_scan_completed(struct ieee80211_hw *hw, struct cfg80211_scan_info *info)
{
	struct lx_radio *radio = radio_of(hw);

	lx_os_lock();
	radio->scan = info != NULL && info->aborted ? 3 : 2;
	lx_os_wakeup(&radio->scan);
	lx_os_unlock();
}

/* What was heard, the strongest first. Names and addresses of other people's networks: for the log of the run only. */
static void
say_heard(struct lx_radio *radio)
{
	unsigned on_channel[200] = { 0 }, low = 0, high = 0, open = 0, nameless = 0;
	int strongest = -128, weakest = 127;
	char line[400] = "";
	bool said[HEARD_MOST] = { false };

	for (unsigned n = 0; n < radio->heard_count; n++) {
		const struct lx_heard *network = NULL;
		char name[33], address[18];
		unsigned which = 0, channel;
		bool wanted;

		for (unsigned i = 0; i < radio->heard_count; i++) {
			if (!said[i] && (network == NULL || radio->heard[i].signal > network->signal)) {
				network = &radio->heard[i];
				which = i;
			}
		}
		said[which] = true;
		for (unsigned i = 0; i < network->name_length; i++) {
			name[i] = network->name[i] >= 0x20 && network->name[i] < 0x7f ? (char)network->name[i] : '?';
		}
		name[network->name_length] = 0;
		channel = channel_of(network->frequency);
		if (channel < nitems(on_channel)) {
			on_channel[channel]++;
		}
		*(network->frequency < 4000 ? &low : &high) += 1;
		open += !(network->capability & 0x10);
		nameless += network->name_length == 0 || network->name[0] == 0;
		strongest = network->signal > strongest ? network->signal : strongest;
		weakest = network->signal < weakest ? network->signal : weakest;
		/* (the network that is wanted is the user's own: its name is not said even here) */
		wanted = radio->want_length != 0 && network->name_length == radio->want_length &&
		    memcmp(network->name, radio->want, radio->want_length) == 0;
		/* (nor is its address said: the BSSID of the user's own access point says where the user is) */
		snprintf(address, sizeof(address), "%02x:%02x:%02x:%02x:%02x:%02x", network->sender[0], network->sender[1],
		    network->sender[2], network->sender[3], network->sender[4], network->sender[5]);
		printf("lx: heard: channel %3u (%u MHz) %4d dBm  %s  %s, %u times  \"%s\"\n", channel,
		    network->frequency, network->signal, wanted ? "xx:xx:xx:xx:xx:xx" : address, !(network->capability & 0x10) ? "open" :
		    network->protected ? "RSN" : "protected", network->times, wanted ? "(the network that is wanted)" : name);
	}
	for (unsigned channel = 0; channel < nitems(on_channel); channel++) {
		if (on_channel[channel] != 0) {
			snprintf(line + strlen(line), sizeof(line) - strlen(line), " %u on %u,", on_channel[channel], channel);
		}
	}
	printf("lx: THE SCAN HEARD %u NETWORKS (access points): %u at 2.4 GHz, %u at 5 GHz; by channel:%s the strongest at %d dBm, "
	    "the weakest at %d; %u open, %u without a name; %u frames in all, %u of them neither beacon nor answer to a probe%s\n",
	    radio->heard_count, low, high, line, radio->heard_count ? strongest : 0, radio->heard_count ? weakest : 0, open, nameless,
	    radio->frames, radio->others, radio->heard_lost ? "; MORE WERE HEARD THAN THERE WAS ROOM FOR" : "");
}

/* ---- frames ------------------------------------------------------------------------------------------ */

/* A frame for the driver to send: `length` bytes at the returned place, in a buffer the radio can read. */
static struct sk_buff *
frame_new(struct lx_radio *radio, unsigned length, uint8_t **bytes)
{
	struct sk_buff *skb = dev_alloc_skb(length + 256);
	struct ieee80211_tx_info *info;

	if (skb == NULL) {
		return (NULL);
	}
	skb_reserve(skb, 128);			/* (room in front for what the driver puts there) */
	*bytes = skb_put(skb, length);
	info = IEEE80211_SKB_CB(skb);
	bzero(info, sizeof(*info));
	info->control.vif = radio->vif;
	info->band = radio->channel != NULL ? radio->channel->def.chan->band : NL80211_BAND_2GHZ;
	return (skb);
}

static void
frame_send(struct lx_radio *radio, struct sk_buff *skb)
{
	struct ieee80211_tx_control control = { .sta = radio->sta };

	radio->ops->tx(&radio->hw, &control, skb);
}

/* The 24 bytes a management frame to the access point begins with (the kind: 0xb0 authentication, 0x00 association request, ...). */
static uint8_t *
management(struct lx_radio *radio, uint8_t *frame, unsigned kind)
{
	bzero(frame, 24);
	frame[0] = (uint8_t)kind;
	memcpy(frame + 4, radio->target.address, ETH_ALEN);
	memcpy(frame + 10, radio->vif->addr, ETH_ALEN);
	memcpy(frame + 16, radio->target.address, ETH_ALEN);
	return (frame + 24);
}

/* An Ethernet frame, through the driver's data path: the firmware makes 802.11 of it, and ciphers it once there is a key. */
static bool
ethernet_send(struct lx_radio *radio, const uint8_t *frame, unsigned length)
{
	struct sk_buff *skb;
	uint8_t *bytes;

	if (radio->vif == NULL || radio->sta == NULL || (skb = frame_new(radio, length, &bytes)) == NULL) {
		radio->sent_lost++;
		return (false);
	}
	memcpy(bytes, frame, length);
	IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_HW_80211_ENCAP;
	IEEE80211_SKB_CB(skb)->control.hw_key = radio->pairwise_key;
	radio->sent++;
	frame_send(radio, skb);
	return (true);
}

/*
 * An 802.11 data frame made into the Ethernet frame it carries, in place: the driver hands two
 * kinds over in 802.11 although the firmware had them as Ethernet -- the handshake's, and what
 * was sent to everybody and deciphered (dp_rx.c: ath11k_dp_rx_h_undecap()). The header is 24
 * bytes, more with a fourth address, the QoS field, the HT field and, if the driver left it
 * there, the cipher's 8 bytes; then 8 bytes of LLC and SNAP whose last two are the type.
 */
static bool
to_ethernet(struct sk_buff *skb, bool cipher_header_gone)
{
	const uint8_t *f = skb->data;
	unsigned control = f[0] | f[1] << 8, header = 24;
	uint8_t to[ETH_ALEN], from[ETH_ALEN], type[2], *e;

	if ((control & 0x000c) != 0x0008 || skb->len < 32) {
		return (false);
	}
	memcpy(to, control & 0x0100 ? f + 16 : f + 4, ETH_ALEN);
	memcpy(from, (control & 0x0300) == 0x0300 ? f + 24 : control & 0x0200 ? f + 16 : f + 10, ETH_ALEN);
	header += (control & 0x0300) == 0x0300 ? 6 : 0;
	header += control & 0x0080 ? 2 : 0;
	header += (control & 0x8080) == 0x8080 ? 4 : 0;
	header += (control & 0x4000) && !cipher_header_gone ? 8 : 0;
	if (skb->len < header + 8 || f[header] != 0xaa || f[header + 1] != 0xaa || f[header + 2] != 0x03) {
		return (false);
	}
	memcpy(type, f + header + 6, 2);
	e = skb_pull(skb, header + 8 - 14);
	memcpy(e, to, ETH_ALEN);
	memcpy(e + 6, from, ETH_ALEN);
	memcpy(e + 12, type, 2);
	return (true);
}

/* A message of the handshake from the access point: answered at once; the keys are for join() to give to the driver. */
static void
handshake_message(struct lx_radio *radio, const uint8_t *frame, unsigned length)
{
	uint8_t reply[14 + LX_WPA_REPLY_MOST];
	unsigned reply_length = 0;
	const char *why = "";
	int said;

	radio->eapol++;
	if (radio->sta == NULL || memcmp(frame + 6, radio->target.address, ETH_ALEN) != 0) {
		return;
	}
	said = lx_wpa_message(&radio->wpa, frame + 14, length - 14, reply + 14, &reply_length, &why);
	if (reply_length != 0) {
		memcpy(reply, radio->target.address, ETH_ALEN);
		memcpy(reply + 6, radio->vif->addr, ETH_ALEN);
		reply[12] = 0x88;
		reply[13] = 0x8e;
		ethernet_send(radio, reply, 14 + reply_length);
	}
	printf("lx: the handshake: a message of %u bytes from the access point: %s%s\n", length - 14, said == LX_WPA_ANSWER ?
	    "its first; answered with ours (message 2)" : said == LX_WPA_KEYS ? "its second, SIGNED WITH THE KEY WE HAVE TOO, and "
	    "with the group's key; answered (message 4)" : said == LX_WPA_GROUP ? "a new key for the group; answered" :
	    said == LX_WPA_BAD ? "NOT GOOD: " : "not one to answer", why);
	if (said == LX_WPA_GROUP && radio->joined) {
		queue_work(radio->work, &radio->group_work);
	}
	if (said != LX_WPA_NOTHING) {
		/*
		 * The result of the handshake is not last-writer-wins: once message 3 has passed its MIC (KEYS) a later frame -- an
		 * unsigned one from anyone in range can say BAD or ANSWER -- must not hide it, or the join would time out although
		 * the keys are agreed (IEEE 802.11i, 8.5.3: only a verified message counts).
		 */
		lx_os_lock();
		if (radio->handshake != LX_WPA_KEYS) {
			radio->handshake = said;
			radio->handshake_why = why;
		}
		lx_os_wakeup(&radio->handshake);
		lx_os_unlock();
	}
}

/* An Ethernet frame the radio has received. */
static void
ethernet_received(struct lx_radio *radio, struct sk_buff *skb)
{
	if (skb->len >= 14 && skb->data[12] == 0x88 && skb->data[13] == 0x8e) {
		handshake_message(radio, skb->data, skb->len);
	} else if (radio->joined && skb->len >= 14) {
		*(skb->data[0] & 1 ? &radio->received_group : &radio->received) += 1;
		lx_os_net_input(skb->data, skb->len);
	}
}

/* A management frame from the access point of the network being joined. */
static void
management_received(struct lx_radio *radio, const uint8_t *f, unsigned length)
{
	int answer = ANSWER_NONE;
	unsigned status = 0;

	if (radio->sta == NULL || length < 26 || memcmp(f + 10, radio->target.address, ETH_ALEN) != 0 ||
	    memcmp(f + 4, radio->vif->addr, ETH_ALEN) != 0) {
		return;
	}
	if (f[0] == 0xb0 && length >= 30) {		/* authentication: algorithm, step (2: the answer), status */
		status = f[28] | f[29] << 8;
		answer = (f[26] | f[27] << 8) != 2 ? ANSWER_NONE : status == 0 ? ANSWER_AUTHENTICATED : ANSWER_REFUSED;
	} else if (f[0] == 0x10 && length >= 30) {	/* association response: capabilities, status, our number, elements */
		status = f[26] | f[27] << 8;
		answer = status == 0 ? ANSWER_ASSOCIATED : ANSWER_REFUSED;
		lx_os_lock();
		radio->aid = (uint16_t)((f[28] | f[29] << 8) & 0x3fff);
		radio->answer_length = length - 30 < ELEMENTS_MOST ? length - 30 : ELEMENTS_MOST;
		memcpy(radio->answer_elements, f + 30, radio->answer_length);
		lx_os_unlock();
	} else if (f[0] == 0xd0 && length >= 28 && f[24] == 3 && radio->reached >= IEEE80211_STA_ASSOC && lx_os_option("wifi_ba")) {
		/* an action frame, block ack's: ADDBA request (0) or DELBA (2); done on the driver's terms in ba_handle() */
		unsigned tid;

		lx_os_lock();
		if (f[25] == 0 && length >= 33) {
			unsigned params = f[27] | f[28] << 8;

			tid = params >> 2 & 7;
			radio->ba[tid].start = true;
			radio->ba[tid].amsdu = params & 1;
			radio->ba[tid].size = (uint16_t)(params >> 6);
			radio->ba[tid].token = f[26];
			radio->ba[tid].timeout = (uint16_t)(f[29] | f[30] << 8);
			radio->ba[tid].ssn = (uint16_t)((f[31] | f[32] << 8) >> 4);
			radio->ba_asked |= (uint8_t)(1u << tid);
		} else if (f[25] == 2) {
			tid = (f[26] | f[27] << 8) >> 12 & 7;
			radio->ba[tid].start = false;
			radio->ba_asked |= (uint8_t)(1u << tid);
		}
		lx_os_unlock();
		queue_work(radio->work, &radio->ba_work);
		return;
	} else if (f[0] == 0xc0 || f[0] == 0xa0) {	/* the access point shows us the door: with a reason */
		status = f[24] | f[25] << 8;
		answer = ANSWER_GONE;
		lx_tell("lx: THE ACCESS POINT %s US, reason %u\n", f[0] == 0xc0 ? "DEAUTHENTICATES" : "DISASSOCIATES", status);
		if (radio->joined) {
			radio->joined = false;
			radio->last_error = ECONNRESET;
			lx_os_net_link(0);
			lx_os_station_lost(ECONNRESET);
		}
	}
	if (answer != ANSWER_NONE) {
		lx_os_lock();
		radio->answer = answer;
		radio->answer_status = (uint16_t)status;
		lx_os_wakeup(&radio->answer);
		lx_os_unlock();
	}
}

static void boundary_country(char *country);
#include "lx_awdl.inc"
#include "lx_nan.inc"

/*
 * A frame the radio has received, with the driver's description behind it (where, how strong,
 * and in which form: an Ethernet frame, or 802.11 as it was on the air).
 */
void
linuxkpi_ieee80211_rx(struct ieee80211_hw *hw, struct sk_buff *skb, struct ieee80211_sta *sta, struct napi_struct *napi,
    struct list_head *list)
{
	struct lx_radio *radio = radio_of(hw);
	const struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);

	radio->frames++;
	if (radio->joined && ((status->flag & RX_FLAG_8023) || (skb->len >= 24 && (skb->data[0] & 0x0c) == 0x08))) {
		radio->counts.rx++;
		radio->rx_rate = (uint32_t)status->encoding << 24 | (uint32_t)status->bw << 20 |
		    (uint32_t)(status->encoding == RX_ENC_HE ? status->he_gi : (status->enc_flags & RX_ENC_FLAG_SHORT_GI) != 0) << 16 |
		    (uint32_t)status->nss << 8 | status->rate_idx;
	}
	if (radio->awdl != NULL && !(status->flag & RX_FLAG_FAILED_FCS_CRC) && awdl_receive(radio, skb->data, skb->len, status->freq,
	    status->signal, (status->flag & RX_FLAG_8023) != 0)) {
		;					/* (AWDL's data) */
	} else if (status->flag & RX_FLAG_8023) {
		ethernet_received(radio, skb);
	} else if (skb->len >= 36 && (skb->data[0] == 0x80 || skb->data[0] == 0x50)) {	/* a beacon, an answer to a probe */
		heard(radio, skb->data, skb->len, status->freq, status->signal);
	} else if (skb->len >= 24 && (skb->data[0] & 0x0c) == 0x00) {
		radio->others++;
		management_received(radio, skb->data, skb->len);
	} else if (to_ethernet(skb, (status->flag & RX_FLAG_IV_STRIPPED) != 0)) {
		ethernet_received(radio, skb);
	} else {
		radio->others++;
	}
	dev_kfree_skb_any(skb);
}

/* ---- the station: an interface, a scan ---------------------------------------------------------------- */

/* The radio started and an interface in station mode on it, as mac80211 brings one up. 0, or an errno. */
static int
station_up(struct lx_radio *radio)
{
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_vif *vif;
	int ret;

	if (radio->vif != NULL) {
		return (0);
	}
	if (is_zero_ether_addr(hw->wiphy->perm_addr)) {
		lx_tell("lx: THE RADIO HAS NO ADDRESS (the kernel was given none, and the firmware has none): no interface is made\n");
		return (EADDRNOTAVAIL);
	}
	radio->vif_memory = kzalloc(64 + sizeof(*vif) + hw->vif_data_size, GFP_KERNEL);
	if (radio->vif_memory == NULL) {
		return (ENOMEM);
	}
	vif = (struct ieee80211_vif *)roundup2((uintptr_t)radio->vif_memory, 64);
	vif->type = NL80211_IFTYPE_STATION;
	memcpy(vif->addr, hw->wiphy->perm_addr, ETH_ALEN);
	memcpy(vif->bss_conf.addr, hw->wiphy->perm_addr, ETH_ALEN);
	vif->bss_conf.vif = vif;
	vif->bss_conf.bssid = no_network;	/* (the driver compares every beacon's sender with it) */
	vif->link_conf[0] = &vif->bss_conf;
	/* the firmware is to take Ethernet frames and to give them, if the driver offers that (its frame mode) */
	if (ieee80211_hw_check(hw, SUPPORTS_TX_ENCAP_OFFLOAD)) {
		vif->offload_flags |= IEEE80211_OFFLOAD_ENCAP_ENABLED;
	}
	if (ieee80211_hw_check(hw, SUPPORTS_RX_DECAP_OFFLOAD)) {
		vif->offload_flags |= IEEE80211_OFFLOAD_DECAP_ENABLED;
	}

	mutex_lock(&hw->wiphy->mtx);
	ret = radio->ops->start(hw);
	printf("lx: the radio is started: %d\n", ret);
	if (ret == 0) {
		radio->started = true;
		ret = radio->ops->add_interface(hw, vif);
		printf("lx: an interface in station mode is added to it: %d (Ethernet frames %s the firmware, %s it)\n", ret,
		    vif->offload_flags & IEEE80211_OFFLOAD_ENCAP_ENABLED ? "to" : "NOT to", vif->offload_flags &
		    IEEE80211_OFFLOAD_DECAP_ENABLED ? "from" : "NOT from");
		if (ret == 0) {
			radio->vif = vif;
		}
	}
	mutex_unlock(&hw->wiphy->mtx);
	return (-ret);
}

static void
station_down(struct lx_radio *radio)
{
	struct ieee80211_hw *hw = &radio->hw;

	mutex_lock(&hw->wiphy->mtx);
	if (radio->vif != NULL) {
		radio->ops->remove_interface(hw, radio->vif);
		radio->vif = NULL;
	}
	if (radio->started) {
		radio->ops->stop(hw, false);
		radio->started = false;
	}
	mutex_unlock(&hw->wiphy->mtx);
	kfree(radio->vif_memory);
	radio->vif_memory = NULL;
	kfree(radio->awdl_proto);
	radio->awdl_proto = NULL;
	printf("lx: the interface is removed and the radio stopped\n");
}

/*
 * A scan of every channel the regulatory domain allows, or of those `what` names. With a name
 * the radio asks for that network on every channel where it may send (a probe request; and the
 * access points that hear it answer); without one it asks for any network there, or, if it
 * is to be `quiet`, only listens. 0 when the driver has said the scan is over.
 */
static int
station_scan(struct lx_radio *radio, const uint8_t *name, unsigned name_length, bool quiet, const struct hakios_sta_scan *what)
{
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_scan_request *request;
	struct cfg80211_ssid asked;
	unsigned long long began;
	int channels = 0, ret;

	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		channels += hw->wiphy->bands[band] != NULL ? hw->wiphy->bands[band]->n_channels : 0;
	}
	request = kzalloc(sizeof(*request) + channels * sizeof(request->req.channels[0]), GFP_KERNEL);
	if (request == NULL) {
		return (ENOMEM);
	}
	request->req.wiphy = hw->wiphy;
	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *has = hw->wiphy->bands[band];

		for (int i = 0; has != NULL && i < has->n_channels; i++) {
			bool wanted = what == NULL || what->frequency_count == 0;

			for (unsigned k = 0; what != NULL && k < what->frequency_count && !wanted; k++) {
				wanted = what->frequencies[k] == has->channels[i].center_freq;
			}
			if (wanted && !(has->channels[i].flags & IEEE80211_CHAN_DISABLED)) {
				request->req.channels[request->req.n_channels++] = &has->channels[i];
			}
		}
	}
	if (request->req.n_channels == 0) {
		kfree(request);
		return (EINVAL);
	}
	if (!quiet) {				/* (a name of no length asks for every network) */
		bzero(&asked, sizeof(asked));
		memcpy(asked.ssid, name, name_length);
		asked.ssid_len = (uint8_t)name_length;
		request->req.ssids = &asked;
		request->req.n_ssids = 1;
	}
	if (what != NULL && what->dwell_ms != 0) {
		request->req.duration = what->dwell_ms;
	}
	radio->scan = 1;
	radio->frames = radio->others = radio->heard_count = radio->heard_lost = 0;
	began = lx_os_nanoseconds();
	mutex_lock(&hw->wiphy->mtx);
	ret = radio->ops->hw_scan(hw, radio->vif, request);
	mutex_unlock(&hw->wiphy->mtx);
	printf("lx: THE DRIVER IS ASKED TO SCAN %d channels, %s: %d\n", request->req.n_channels, quiet ? "listening only" :
	    name_length != 0 ? "asking for one network by name where it may send" : "asking for any network where it may send", ret);
	if (ret == 0) {
		lx_os_lock();
		while (radio->scan == 1 && lx_os_nanoseconds() - began < 40000000000ull) {
			lx_os_sleep(&radio->scan, 100 * 1000000ull);
		}
		lx_os_unlock();
		printf("lx: %llu ms later the scan is %s\n", (lx_os_nanoseconds() - began) / 1000000ull, radio->scan == 2 ? "OVER" :
		    radio->scan == 3 ? "GIVEN UP by the driver" : "NOT OVER: the driver has not said so");
		say_heard(radio);
		if (radio->scan == 1 && radio->ops->cancel_hw_scan != NULL) {
			mutex_lock(&hw->wiphy->mtx);
			radio->ops->cancel_hw_scan(hw, radio->vif);
			mutex_unlock(&hw->wiphy->mtx);
		}
	}
	kfree(request);
	return (ret != 0 ? -ret : radio->scan == 2 ? 0 : ETIMEDOUT);
}

/* An interface, a scan that only listens, and down again: what the radio hears is said. 0, or an errno. */
int
lx_station_scan(void)
{
	struct lx_radio *radio = the_radio;
	int error;

	if (radio == NULL || !radio->registered) {
		printf("lx: no radio is registered: nothing to scan with\n");
		return (ENXIO);
	}
	if ((error = station_up(radio)) == 0) {
		error = station_scan(radio, NULL, 0, true, NULL);
	}
	station_down(radio);
	return (error);
}

/* ---- the station: block ack -------------------------------------------------------------------------- */

/*
 * The access point's requests to send us frames in aggregates (A-MPDU) for a traffic class, and to
 * stop doing so, as mac80211 handles them (net/mac80211/agg-rx.c): the driver told (its
 * ampdu_action, which sets up the firmware's reorder queue for the class), then the answer, ADDBA
 * response, with the window size the driver can take. Without this every frame goes on its own
 * and the link carries about a third of what it could. On the driver's work queue: the driver's
 * call sends WMI commands, which the thread that brought the request must be free to see answered.
 */
static void
ba_handle(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, ba_work);
	struct ieee80211_hw *hw = &radio->hw;

	for (unsigned tid = 0; tid < 8; tid++) {
		struct ieee80211_ampdu_params params = { .sta = radio->sta, .tid = (uint8_t)tid };
		struct sk_buff *skb;
		uint8_t *frame;
		bool asked;
		int ret = 0;

		lx_os_lock();
		asked = (radio->ba_asked & 1u << tid) != 0;
		radio->ba_asked &= (uint8_t)~(1u << tid);
		params.ssn = radio->ba[tid].ssn;
		params.timeout = radio->ba[tid].timeout;
		params.amsdu = radio->ba[tid].amsdu;
		params.buf_size = radio->ba[tid].size == 0 || radio->ba[tid].size > hw->max_rx_aggregation_subframes ?
		    hw->max_rx_aggregation_subframes : radio->ba[tid].size;
		lx_os_unlock();
		if (!asked || radio->sta == NULL || radio->reached < IEEE80211_STA_ASSOC) {
			continue;
		}
		mutex_lock(&hw->wiphy->mtx);
		if (radio->ba[tid].active) {			/* a new request for a class that has one: the old one goes first */
			params.action = IEEE80211_AMPDU_RX_STOP;
			radio->ops->ampdu_action(hw, radio->vif, &params);
			radio->ba[tid].active = false;
		}
		if (radio->ba[tid].start) {
			params.action = IEEE80211_AMPDU_RX_START;
			ret = radio->ops->ampdu_action(hw, radio->vif, &params);
			radio->ba[tid].active = ret == 0;
		}
		mutex_unlock(&hw->wiphy->mtx);
		if (!radio->ba[tid].start) {
			continue;
		}
		radio->ba_sessions += ret == 0;
		radio->ba_refused += ret != 0;
		lx_tell("lx: BLOCK ACK for traffic class %u: the access point asks to send aggregates of up to %u frames; the driver "
		    "takes %u: %d\n", tid, radio->ba[tid].size, params.buf_size, ret);
		if ((skb = frame_new(radio, 24 + 9, &frame)) == NULL) {
			continue;
		}
		frame = management(radio, frame, 0xd0);
		frame[0] = 3;				/* block ack */
		frame[1] = 1;				/* ADDBA response */
		frame[2] = radio->ba[tid].token;
		frame[3] = ret == 0 ? 0 : 37;		/* success, or "the request has been declined" */
		frame[4] = 0;
		{
			unsigned answer = (params.amsdu ? 1u : 0u) | 2u | tid << 2 | (unsigned)params.buf_size << 6;

			frame[5] = (uint8_t)answer;
			frame[6] = (uint8_t)(answer >> 8);
		}
		frame[7] = (uint8_t)params.timeout;
		frame[8] = (uint8_t)(params.timeout >> 8);
		frame_send(radio, skb);
	}
}

#include "lx_80211_station.inc"