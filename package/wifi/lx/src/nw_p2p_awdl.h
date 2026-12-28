/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room WCN7850 multi-VDEV, off-channel Remain-On-Channel (ROC), and
 * Apple AWDL Vendor-Specific Action frame TX/RX helpers for Ath12kWifi.
 * Plain C types only; zero Linux header dependencies; safe in freestanding
 * kernel builds and host ASan/UBSan tests. */
#ifndef NW_P2P_AWDL_H
#define NW_P2P_AWDL_H

#include <linux/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- WCN7850 Multi-VDEV Capacity & WMI Constants ---- */
/* Matches ath12k_wifi7_wmi_init_wcn7850(): config->num_vdevs = 4. */
#define NW_P2P_MAX_VDEVS           4u
#define NW_P2P_PRIMARY_VDEV_ID     0u
#define NW_P2P_VDEV_INVALID        0xffu

/* WMI VDEV type/subtype values matching WCN7850 firmware ABI. */
#define NW_WMI_VDEV_TYPE_UNSPEC         0u
#define NW_WMI_VDEV_TYPE_AP             1u
#define NW_WMI_VDEV_TYPE_STA            2u
#define NW_WMI_VDEV_TYPE_IBSS           3u
#define NW_WMI_VDEV_TYPE_MONITOR        4u

#define NW_WMI_VDEV_SUBTYPE_NONE        0u
#define NW_WMI_VDEV_SUBTYPE_P2P_DEVICE  1u
#define NW_WMI_VDEV_SUBTYPE_P2P_CLIENT  2u
#define NW_WMI_VDEV_SUBTYPE_P2P_GO      3u

/* WMI PHY modes used in WMI_VDEV_START_REQUEST_CMDID descriptors. */
#define NW_WMI_MODE_11A                 0u
#define NW_WMI_MODE_11G                 1u
#define NW_WMI_MODE_11NA_HT20           7u
#define NW_WMI_MODE_11NG_HT20           8u
#define NW_WMI_MODE_11AC_VHT20          11u
#define NW_WMI_MODE_11AC_VHT40          12u
#define NW_WMI_MODE_11AC_VHT80          13u
#define NW_WMI_MODE_11AX_HE20           18u
#define NW_WMI_MODE_11AX_HE40           19u
#define NW_WMI_MODE_11AX_HE80           20u

/* ---- AWDL Social Channels & Off-Channel ROC Bounds ---- */
#define NW_AWDL_SOCIAL_CH_6_MHZ         2437u
#define NW_AWDL_SOCIAL_CH_44_MHZ        5220u
#define NW_AWDL_SOCIAL_CH_149_MHZ       5745u

#define NW_ROC_MIN_DWELL_MS             16u     /* ~1 Availability Window (16 TU) */
#define NW_ROC_MAX_DWELL_MS             5000u   /* matches ath12k max_remain_on_channel_duration */
#define NW_ROC_START_TIMEOUT_MS         3000u   /* matches ath12k on_channel completion timeout */
#define NW_ROC_SCAN_ID_BASE             0x41570000u

/* ---- 802.11 & Apple AWDL Vendor-Specific Action Frame Constants ---- */
#define NW_IEEE80211_HDR_LEN            24u
#define NW_IEEE80211_FCTL_FTYPE_MASK    0x000cu
#define NW_IEEE80211_FCTL_FTYPE_MGMT    0x0000u
#define NW_IEEE80211_FCTL_STYPE_MASK    0x00f0u
#define NW_IEEE80211_FCTL_STYPE_ACTION  0x00d0u
#define NW_IEEE80211_FCTL_STYPE_ACTION_NOACK 0x00e0u
#define NW_IEEE80211_FCTL_PROTECTED     0x4000u
#define NW_IEEE80211_FC_MGMT_ACTION     0x00d0u

#define NW_WLAN_CATEGORY_VENDOR_SPEC    0x7fu
#define NW_AWDL_OUI_0                   0x00u
#define NW_AWDL_OUI_1                   0x17u
#define NW_AWDL_OUI_2                   0xf2u
#define NW_AWDL_ACTION_TYPE             0x08u
#define NW_AWDL_VERSION_1_0             0x10u
#define NW_AWDL_SUBTYPE_PSF             0x00u   /* Periodic Synchronization Frame */
#define NW_AWDL_SUBTYPE_MIF             0x03u   /* Master Indication Frame */

#define NW_AWDL_VENDOR_HDR_LEN          4u      /* category (1) + OUI (3) */
#define NW_AWDL_FIXED_BODY_LEN          12u     /* type, ver, sub, rsv, phy_tx(4), target_tx(4) */
#define NW_AWDL_MIN_ACTION_FRAME_LEN    (NW_IEEE80211_HDR_LEN + NW_AWDL_VENDOR_HDR_LEN + NW_AWDL_FIXED_BODY_LEN)
#define NW_AWDL_MAX_FRAME_LEN           1500u
#define NW_AWDL_TLV_HDR_LEN             3u      /* type (1) + length (LE16) */

/* Bounded RX ring capacity (power of two; zero heap allocation inside RX path). */
#define NW_AWDL_RX_RING_SLOTS           32u
#define NW_AWDL_RX_DEDUP_SLOTS          8u
#define NW_AWDL_RX_DEDUP_WINDOW_US      50000ULL

enum nw_vdev_role {
  NW_VDEV_ROLE_NONE = 0,
  NW_VDEV_ROLE_STA = 1,
  NW_VDEV_ROLE_P2P_DEVICE = 2,
  NW_VDEV_ROLE_AWDL = 3,
  NW_VDEV_ROLE_P2P_CLIENT = 4,
  NW_VDEV_ROLE_P2P_GO = 5,
};

enum nw_vdev_state {
  NW_VDEV_STATE_FREE = 0,
  NW_VDEV_STATE_CREATED = 1,
  NW_VDEV_STATE_STARTED = 2,
  NW_VDEV_STATE_STOPPING = 3,
};

/* Primary STA coexistence snapshot used to gate secondary VDEV & ROC actions. */
struct nw_sta_coex_state {
  bool radio_enabled;
  bool sleeping;
  bool scanning;
  bool authenticating;  /* auth / assoc / 4-way handshake in progress */
  bool connected;
  bool high_throughput; /* STA en0 actively streaming high-rate traffic */
  bool bulk_throughput; /* STA en0 sustained bulk download/upload (>= 500 frames / 250 ms) */
  bool sta_active;      /* STA en0 has recent interactive traffic (ping / SSH / web) */
  uint32_t home_freq_mhz;
};

/* WMI descriptors matching WCN7850 ath12k command parameters. */
struct nw_vdev_wmi_create_desc {
  uint8_t vdev_id;
  uint8_t pdev_id;
  uint32_t wmi_type;
  uint32_t wmi_subtype;
  uint32_t tx_streams_2g;
  uint32_t rx_streams_2g;
  uint32_t tx_streams_5g;
  uint32_t rx_streams_5g;
  uint8_t mac[6];
};

struct nw_vdev_wmi_start_desc {
  uint8_t vdev_id;
  uint32_t freq_mhz;
  uint32_t center_freq1_mhz;
  uint16_t bandwidth_mhz;
  uint16_t beacon_interval;
  uint8_t dtim_period;
  uint32_t phy_mode;
  bool passive;
  int8_t max_power_dbm;
  int8_t max_reg_power_dbm;
};

struct nw_vdev_wmi_stop_desc {
  uint8_t vdev_id;
};

struct nw_vdev_wmi_delete_desc {
  uint8_t vdev_id;
};

struct nw_vdev_entry {
  uint8_t vdev_id;
  enum nw_vdev_role role;
  enum nw_vdev_state state;
  uint32_t wmi_type;
  uint32_t wmi_subtype;
  uint8_t mac[6];
  uint32_t freq_mhz;
  uint16_t bandwidth_mhz;
};

struct nw_vdev_table {
  bool initialized;
  uint8_t pdev_id;
  uint8_t active_count;
  struct nw_vdev_entry entries[NW_P2P_MAX_VDEVS];
};

/* ---- Multi-VDEV & MAC Derivation Helpers ---- */
bool nw_p2p_mac_is_valid_unicast(const uint8_t mac[6]);
bool nw_p2p_mac_is_broadcast(const uint8_t mac[6]);
int nw_p2p_derive_mac(const uint8_t primary_mac[6], uint8_t vdev_slot, uint8_t out_mac[6]);

bool nw_p2p_sta_coex_allows_create(const struct nw_sta_coex_state *coex);
bool nw_p2p_sta_coex_allows_roc(const struct nw_sta_coex_state *coex);

int nw_vdev_table_init(struct nw_vdev_table *table, const uint8_t primary_mac[6], uint8_t pdev_id);
void nw_vdev_set_primary_state(struct nw_vdev_table *table, bool started, uint32_t home_freq_mhz);
int nw_vdev_create_secondary(struct nw_vdev_table *table, enum nw_vdev_role role,
                             const uint8_t *explicit_mac, const struct nw_sta_coex_state *coex,
                             uint8_t *out_vdev_id, struct nw_vdev_wmi_create_desc *out_desc);
int nw_vdev_start(struct nw_vdev_table *table, uint8_t vdev_id, uint32_t freq_mhz, uint16_t bw_mhz,
                  const struct nw_sta_coex_state *coex, struct nw_vdev_wmi_start_desc *out_desc);
int nw_vdev_stop(struct nw_vdev_table *table, uint8_t vdev_id, struct nw_vdev_wmi_stop_desc *out_desc);
int nw_vdev_stop_complete(struct nw_vdev_table *table, uint8_t vdev_id);
int nw_vdev_delete(struct nw_vdev_table *table, uint8_t vdev_id, struct nw_vdev_wmi_delete_desc *out_desc);
const struct nw_vdev_entry *nw_vdev_get(const struct nw_vdev_table *table, uint8_t vdev_id);
const struct nw_vdev_entry *nw_vdev_find_by_role(const struct nw_vdev_table *table, enum nw_vdev_role role);

/* ---- Off-Channel Remain-On-Channel (ROC) State Machine ---- */
enum nw_roc_state {
  NW_ROC_IDLE = 0,
  NW_ROC_STARTING = 1,
  NW_ROC_ON_CHANNEL = 2,
  NW_ROC_CANCELLING = 3,
};

enum nw_roc_end_reason {
  NW_ROC_END_NONE = 0,
  NW_ROC_END_EXPIRED = 1,
  NW_ROC_END_CANCELLED = 2,
  NW_ROC_END_PREEMPT_SCAN = 3,
  NW_ROC_END_PREEMPT_ROAM = 4,
  NW_ROC_END_PREEMPT_SLEEP = 5,
  NW_ROC_END_START_TIMEOUT = 6,
  NW_ROC_END_FW_ERROR = 7,
};

/* WMI_START_SCAN_CMDID single-channel passive ROC descriptor. */
struct nw_roc_wmi_scan_desc {
  uint8_t vdev_id;
  uint32_t scan_id;
  uint32_t freq_mhz;
  uint32_t dwell_ms;
  uint32_t max_scan_time_ms;
  bool passive;
};

struct nw_roc_ops {
  int (*start_hw_roc)(void *ctx, const struct nw_roc_wmi_scan_desc *desc);
  int (*stop_hw_roc)(void *ctx, uint8_t vdev_id, uint32_t scan_id);
  void (*on_ready)(void *ctx, uint64_t cookie, uint32_t freq_mhz, uint32_t dwell_ms);
  void (*on_ended)(void *ctx, uint64_t cookie, uint32_t freq_mhz, uint32_t home_freq_mhz,
                   enum nw_roc_end_reason reason);
};

struct nw_roc_stats {
  uint32_t starts;
  uint32_t completions;
  uint32_t expiries;
  uint32_t cancellations;
  uint32_t preemptions;
  uint32_t start_timeouts;
  uint32_t fw_errors;
  uint32_t rejections;
};

struct nw_roc_engine {
  enum nw_roc_state state;
  uint8_t vdev_id;
  uint64_t cookie;
  uint64_t next_cookie;
  uint32_t scan_id;
  uint32_t target_freq_mhz;
  uint32_t home_freq_mhz;
  uint32_t dwell_ms;
  uint32_t sw_timeout_grace_ms;
  uint64_t requested_at_ms;
  uint64_t on_channel_at_ms;
  uint64_t deadline_ms;
  enum nw_roc_end_reason cancel_reason;
  struct nw_roc_ops ops;
  void *ops_ctx;
  struct nw_roc_stats stats;
};

bool nw_awdl_is_social_channel(uint32_t freq_mhz);
bool nw_awdl_is_supported_channel(uint32_t freq_mhz);

void nw_roc_init(struct nw_roc_engine *roc, const struct nw_roc_ops *ops, void *ctx);
void nw_roc_set_sw_timeout_grace(struct nw_roc_engine *roc, uint32_t grace_ms);
int nw_roc_request(struct nw_roc_engine *roc, const struct nw_vdev_table *vdevs,
                   const struct nw_sta_coex_state *coex, uint8_t vdev_id,
                   uint32_t freq_mhz, uint32_t dwell_ms, uint64_t now_ms,
                   uint64_t *out_cookie);
int nw_roc_on_foreign_chan(struct nw_roc_engine *roc, uint32_t freq_mhz, uint64_t now_ms);
void nw_roc_clamp_dwell(struct nw_roc_engine *roc, uint32_t max_remain_ms, uint64_t now_ms);
uint32_t nw_roc_tick(struct nw_roc_engine *roc, uint64_t now_ms);
uint32_t nw_roc_next_wait_ms(const struct nw_roc_engine *roc, uint64_t now_ms);
uint32_t nw_roc_remaining_dwell_ms(const struct nw_roc_engine *roc, uint64_t now_ms);
int nw_roc_cancel(struct nw_roc_engine *roc, uint64_t cookie, enum nw_roc_end_reason reason);
int nw_roc_preempt(struct nw_roc_engine *roc, enum nw_roc_end_reason reason);
void nw_roc_on_scan_complete(struct nw_roc_engine *roc, bool fw_error);
bool nw_roc_can_tx_offchan(const struct nw_roc_engine *roc, uint8_t vdev_id, uint32_t freq_mhz);
bool nw_roc_can_tx_offchan_with_margin(const struct nw_roc_engine *roc, uint8_t vdev_id,
                                       uint32_t freq_mhz, uint64_t now_ms,
                                       uint32_t min_remain_ms);
int nw_vdev_delete_guarded(struct nw_vdev_table *table, const struct nw_roc_engine *roc,
                           uint8_t vdev_id, struct nw_vdev_wmi_delete_desc *out_desc);

/* ---- Raw 802.11 Management / Apple AWDL Action Frame TX & RX ---- */
struct nw_awdl_action_tx_params {
  uint8_t da[6];
  uint8_t sa[6];
  uint8_t bssid[6]; /* all-zero defaults to fixed AWDL BSSID 00:25:00:FF:94:73 */
  uint16_t seq_num; /* 12-bit 802.11 sequence number (0..4095) */
  uint8_t version;  /* 0 defaults to NW_AWDL_VERSION_1_0 (0x10) */
  uint8_t subtype;  /* NW_AWDL_SUBTYPE_PSF or NW_AWDL_SUBTYPE_MIF */
  uint32_t phy_tx_time_us;
  uint32_t target_tx_time_us;
  const uint8_t *tlv_payload;
  size_t tlv_len;
};

struct nw_mgmt_tx_desc {
  uint8_t vdev_id;
  uint32_t chan_freq_mhz;
  uint32_t frame_len;
  bool offchan;
  bool no_ack;
  bool no_cck;
};

enum nw_mgmt_rx_class {
  NW_MGMT_RX_OTHER = 0,
  NW_MGMT_RX_AWDL_PSF = 1,
  NW_MGMT_RX_AWDL_MIF = 2,
  NW_MGMT_RX_MALFORMED = 3,
  NW_MGMT_RX_AWDL_ACTION = 4,
};

struct nw_awdl_rx_meta {
  uint32_t freq_mhz;
  int8_t rssi_dbm;
  uint64_t rx_ts_us;
  uint32_t phy_tx_time_us;
  uint32_t target_tx_time_us;
  uint16_t seq_num;
  uint8_t da[6];
  uint8_t sa[6];
  uint8_t bssid[6];
  uint8_t awdl_version;
  uint8_t awdl_subtype;
  uint16_t tlv_offset;
  uint16_t tlv_len;
  uint16_t tlv_count;
};

struct nw_awdl_rx_slot {
  struct nw_awdl_rx_meta meta;
  uint16_t len;
  uint8_t frame[NW_AWDL_MAX_FRAME_LEN];
};

struct nw_awdl_rx_stats {
  uint32_t rx_mgmt_total;
  uint32_t rx_mgmt_action;
  uint32_t rx_apple_vendor;
  uint32_t rx_psf;
  uint32_t rx_mif;
  uint32_t rx_action;
  uint32_t rx_enqueued;
  uint32_t rx_popped;
  uint32_t rx_malformed;
  uint32_t rx_dropped_full;
  uint32_t rx_dedup_dropped;
  uint32_t rx_ignored;
};

struct nw_awdl_rx_dedup_entry {
  bool valid;
  uint8_t sa[6];
  uint16_t seq_num;
  uint8_t subtype;
  uint32_t phy_tx_time_us;
  uint64_t rx_ts_us;
};

typedef void (*nw_awdl_rx_callback)(void *ctx, const struct nw_awdl_rx_meta *meta,
                                    const uint8_t *frame, size_t len);

struct nw_awdl_rx_ring {
  bool enabled;
  uint32_t head;
  uint32_t tail;
  uint32_t count;
  nw_awdl_rx_callback callback;
  void *callback_ctx;
  uint8_t dedup_next;
  struct nw_awdl_rx_dedup_entry dedup[NW_AWDL_RX_DEDUP_SLOTS];
  struct nw_awdl_rx_stats stats;
  struct nw_awdl_rx_slot slots[NW_AWDL_RX_RING_SLOTS];
};

extern const uint8_t nw_awdl_default_bssid[6];

int nw_awdl_validate_tlvs(const uint8_t *tlvs, size_t len, uint16_t *out_count);
int nw_awdl_build_action_frame(const struct nw_awdl_action_tx_params *params,
                               uint8_t *out_buf, size_t out_cap, size_t *out_len);
int nw_awdl_wrap_raw_action_frame(const uint8_t *da, const uint8_t sa[6],
                                  const uint8_t *bssid, uint16_t seq_num,
                                  const uint8_t *action_body, size_t body_len,
                                  uint8_t *out_buf, size_t out_cap, size_t *out_len);
int nw_awdl_prepare_mgmt_tx(const struct nw_vdev_table *vdevs, const struct nw_roc_engine *roc,
                            uint8_t vdev_id, uint32_t freq_mhz,
                            const struct nw_awdl_action_tx_params *params,
                            uint8_t *frame_buf, size_t frame_cap,
                            struct nw_mgmt_tx_desc *out_desc);

enum nw_mgmt_rx_class nw_awdl_classify_rx_frame(const uint8_t *frame, size_t len,
                                                uint32_t freq_mhz, int8_t rssi_dbm,
                                                uint64_t rx_ts_us,
                                                struct nw_awdl_rx_meta *out_meta);

void nw_awdl_rx_ring_init(struct nw_awdl_rx_ring *ring, nw_awdl_rx_callback cb, void *ctx);
void nw_awdl_rx_ring_set_enabled(struct nw_awdl_rx_ring *ring, bool enabled);
void nw_awdl_rx_ring_flush(struct nw_awdl_rx_ring *ring);
uint32_t nw_awdl_rx_ring_count(const struct nw_awdl_rx_ring *ring);
enum nw_mgmt_rx_class nw_awdl_rx_ring_ingest(struct nw_awdl_rx_ring *ring,
                                             const uint8_t *frame, size_t len,
                                             uint32_t freq_mhz, int8_t rssi_dbm,
                                             uint64_t rx_ts_us);
int nw_awdl_rx_ring_pop(struct nw_awdl_rx_ring *ring, struct nw_awdl_rx_meta *out_meta,
                        uint8_t *out_buf, size_t out_cap, size_t *out_len);

/* Default-off global RX hook called from ath12k_mgmt_rx_event() when bound.
 * Returns 1 if an Apple AWDL Action frame was consumed, 0 to continue normal
 * mac80211 delivery (always 0 when unbound or disabled). */
void nw_awdl_rx_hook_bind(struct nw_awdl_rx_ring *ring);
void nw_awdl_rx_hook_unbind(struct nw_awdl_rx_ring *ring);
int nw_awdl_is_action_frame(const uint8_t *frame, size_t len);
int nw_awdl_mgmt_rx_hook(const uint8_t *frame, size_t len, uint32_t freq_mhz,
                         int8_t rssi_dbm, uint64_t rx_ts_us);

#ifdef __cplusplus
}
#endif

#endif /* NW_P2P_AWDL_H */
