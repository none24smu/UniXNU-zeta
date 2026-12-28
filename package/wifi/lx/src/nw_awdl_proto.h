/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Apple Wireless Direct Link (AWDL) software protocol core:
 *   - Master election tree with 1536 us phase resync hysteresis & -65 dBm RSSI gate
 *   - 16-slot Availability Window (AW) scheduler with per-peer unicast 5 GHz escalation
 *   - PSF / MIF TLV synthesis and strict parser (Sync, Election v1/v2, ChanSeq,
 *     DataPathState, ServiceParams, ARPA, Version)
 *   - Bounded 16-peer table with EUI-64 fe80:: link-local derivation & 3 s expiry
 *   - Raw 802.11 AWDL Data frame encapsulation & RFC 1042 LLC/SNAP unwrap (<= 1500 B)
 *
 * Plain C types only; zero Linux headers; zero static .bss; safe in freestanding
 * XNU kernel builds and host ASan/UBSan tests. */
#ifndef NW_AWDL_PROTO_H
#define NW_AWDL_PROTO_H

#include "nw_p2p_awdl.h"

#include <linux/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Protocol Constants ---- */
#define NW_AWDL_CHANSEQ_LEN              16u
#define NW_AWDL_AW_PERIOD_TU             16u      /* 16 TU = 16.384 ms per availability window (AW) */
#define NW_AWDL_AW_US                    16384u   /* one AW in microseconds */
/* Each of the 16 channel-sequence slots spans (step count + 1) = 4 AWs = 64 TU, so the sequence repeats
 * every 1024 TU. macOS shows the same: its RRM availability bitmaps give every sequence slot 4 units. */
#define NW_AWDL_SLOT_AWS                 4u
#define NW_AWDL_SLOT_US                  (NW_AWDL_AW_US * NW_AWDL_SLOT_AWS)
#define NW_AWDL_SLOT_MS                  16u
#define NW_AWDL_PSF_PERIOD_MS            110u     /* Periodic Sync Frame cadence */
#define NW_AWDL_MIF_PERIOD_MS            16u      /* Master Indication Frame cadence */
#define NW_AWDL_RESYNC_HYSTERESIS_US     1536u    /* Avoid jitter-induced phase flaps */
#define NW_AWDL_MAX_VALID_TX_DELAY_US    8192u    /* Clamp bogus phy_tx - target_tx (> 0.5 AW) to 0 */
#define NW_AWDL_MAX_SAME_MASTER_DIFF_US  500000u  /* Reject >500 ms same-master cross-tree outliers */
#define NW_AWDL_RESYNC_AHEAD_WINDOW_MS   3000u    /* frames saying we run ahead must agree this long ... */
#define NW_AWDL_RESYNC_AHEAD_MIN_FRAMES  8u       /* ... and this many times before the clock moves back */
#define NW_AWDL_SYNC_MIN_RSSI_DBM        (-65)    /* Sync parent RSSI floor */
/* Diagnostic TLV omissions (find which TLV a peer's parser rejects). */
#define NW_AWDL_OMIT_CHANSEQ         0x01u
#define NW_AWDL_OMIT_ELECTION        0x02u
#define NW_AWDL_OMIT_ELECTION_V2     0x04u
#define NW_AWDL_OMIT_DATA_PATH       0x08u
#define NW_AWDL_OMIT_SERVICE_PARAMS  0x10u
#define NW_AWDL_OMIT_VERSION         0x20u
#define NW_AWDL_OMIT_SERVICE_TLVS    0x40u
#define NW_AWDL_OMIT_HT_CAPS         0x80u
#define NW_AWDL_OMIT_VHT_CAPS        0x0100u
#define NW_AWDL_OMIT_OPCLASS_80      0x0200u
#define NW_AWDL_OPCLASS_5G_80MHZ     128u
#define NW_AWDL_PEER_EXPIRY_MS           5000u    /* Neighbor timeout */
#define NW_AWDL_ESCALATION_HOLD_MS       1200u    /* Hold 5 GHz data slots after SYN/TLS/QUIC/burst */
#define NW_AWDL_ESCALATION_BURST_WIN_MS  250u     /* Small-frame TX burst window */
#define NW_AWDL_ESCALATION_BURST_PKTS    3u       /* Min small data packets in window to escalate */
#define NW_AWDL_ESCALATION_LARGE_LEN     512u     /* Large data frame immediate escalation threshold */
#define NW_AWDL_MAX_PEERS                16u
#define NW_AWDL_DEFAULT_METRIC           60u      /* macOS standard non-AC metric */
#define NW_AWDL_DEVCLASS_MACOS           0x01u
#define NW_AWDL_DEVCLASS_IOS             0x02u
/* Protocol version carried in the 0x15 TLV (not the 0x10 byte of the action frame header): 26C5035r
 * IO80211AWDLPeerManager::buildAWDLVersionTlv writes 0xa2. A peer whose version is <= 0x1f is a "legacy"
 * peer to IO80211AWDLPeer::isLegacyPeerNotRoutable and is only routable once its timeline is within about
 * 6.5 ms of the Mac's, so a 0x10 here kept the Mac from ever posting us to wifip2pd. */
#define NW_AWDL_TLV_VERSION_VALUE        0xa2u

/* AWDL TLV types (verified against macOS 27.3 26C5035r IO80211AWDLPeer::printTlv) */
#define NW_AWDL_TLV_SSTH_REQUEST         0x00u
#define NW_AWDL_TLV_SERVICE_REQUEST      0x01u
#define NW_AWDL_TLV_SERVICE_RESPONSE     0x02u
#define NW_AWDL_TLV_NULL_RESPONSE        0x03u
#define NW_AWDL_TLV_SYNCPARAMS           0x04u
#define NW_AWDL_TLV_ELECTION             0x05u
#define NW_AWDL_TLV_SERVICE_PARAMS       0x06u
#define NW_AWDL_TLV_ENH_DATA_RATE_CAPS   0x07u
#define NW_AWDL_TLV_ENH_DATA_RATE_OPER   0x08u
#define NW_AWDL_TLV_INFRA                0x09u
#define NW_AWDL_TLV_INVITE               0x0au
#define NW_AWDL_TLV_DBG_STRING           0x0bu
#define NW_AWDL_TLV_DATA_PATH_STATE      0x0cu
#define NW_AWDL_TLV_ENCAPSULATED_IP      0x0du
#define NW_AWDL_TLV_ARPA                 0x10u
#define NW_AWDL_TLV_IEEE80211_CNTNR      0x11u
#define NW_AWDL_TLV_CHANSEQ              0x12u
#define NW_AWDL_TLV_SYNC_TREE_PATH       0x14u
#define NW_AWDL_TLV_VERSION              0x15u
#define NW_AWDL_TLV_BLOOM_FILTER         0x16u
#define NW_AWDL_TLV_NAN_SYNC             0x17u
#define NW_AWDL_TLV_ELECTION_V2          0x18u
#define NW_AWDL_TLV_MULTI_PEER_STEERING  0x1du
#define NW_AWDL_TLV_RANGING              0x1eu
#define NW_AWDL_TLV_REALTIME_GROUP       0x1fu

/* Channel Sequence encoding modes (verified against parseAwdlChanSeqFromChanSeqTLV) */
#define NW_AWDL_CHANSEQ_ENC_SIMPLE       0u
#define NW_AWDL_CHANSEQ_ENC_LEGACY       1u
#define NW_AWDL_CHANSEQ_ENC_OPCLASS      3u

/* Service Parameters TLV (0x06) bounds (verified against buildServiceParamTlv / tlvCheckBounds) */
#define NW_AWDL_SERVICE_PARAMS_MIN_VAL_LEN  9u   /* 3 rsv + 2 sui + 4 bitmap (12 B total TLV) */
#define NW_AWDL_SERVICE_PARAMS_MAX_VAL_LEN  41u  /* 9 + 32 value bytes (44 B total TLV) */
#define NW_AWDL_SERVICE_PARAMS_MAX_TLV_LEN  44u
#define NW_AWDL_MAX_SERVICE_TLVS            2048u

/* AWDL operating modes (matching Apple80211 oper_mode conventions) */
#define NW_AWDL_OPER_MODE_OFF            0u
#define NW_AWDL_OPER_MODE_AUTO           1u
#define NW_AWDL_OPER_MODE_DEBUG          2u
#define NW_AWDL_OPER_MODE_SOCIAL         3u

/* AWDL Data frame encapsulation constants (802.11 Data + LLC/SNAP + AWDL data hdr) */
#define NW_IEEE80211_FC_DATA             0x0008u
#define NW_IEEE80211_FCTL_FTYPE_DATA     0x0008u
#define NW_IEEE80211_STYPE_QOS_DATA      0x0080u
#define NW_IEEE80211_FCTL_ORDER          0x8000u
#define NW_AWDL_LLC_LEN                  8u       /* AA AA 03 + OUI(3) + PID(2) */
#define NW_AWDL_DATA_SUBHDR_LEN          8u       /* type(2) + seq(2) + pad(2) + ethertype(2) */
#define NW_AWDL_MAX_MTU                  1500u
#define NW_AWDL_MAX_ETH_FRAME            (14u + NW_AWDL_MAX_MTU)
#define NW_AWDL_MAX_DOT11_DATA_FRAME     (NW_IEEE80211_HDR_LEN + 2u + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN + NW_AWDL_MAX_MTU)

/* Channel encoding helpers (20 MHz opclass + IEEE channel number) */
uint8_t nw_awdl_freq_to_chan(uint32_t freq_mhz);
uint32_t nw_awdl_chan_to_freq(uint8_t chan);
uint8_t nw_awdl_freq_to_opclass(uint32_t freq_mhz);
uint8_t nw_awdl_freq_to_opclass_bw(uint32_t freq_mhz, uint8_t bw_mhz);

/* Derive RFC 4291 EUI-64 link-local IPv6 address (fe80::...) from 6-byte MAC. */
void nw_awdl_mac_to_ipv6_ll(const uint8_t mac[6], uint8_t out_ipv6[16]);

struct nw_awdl_election_state {
  uint8_t flags;
  uint16_t id;
  uint16_t dist_to_master;
  uint8_t master_addr[6];
  uint8_t sync_addr[6];
  uint32_t master_counter;
  uint32_t self_counter;
  uint32_t master_metric;
  uint32_t self_metric;
};

struct nw_awdl_peer {
  bool in_use;
  uint8_t mac[6];
  uint8_t ipv6_ll[16];
  int8_t rssi_dbm;
  uint8_t version;
  uint8_t devclass;
  uint32_t last_freq_mhz;
  uint64_t last_seen_ms;
  uint64_t last_rx_ts_us;
  uint32_t last_phy_tx_us;
  uint32_t last_target_tx_us;
  /* Timestamps captured exclusively from frames that carried TLV 0x04 (SyncParams). */
  uint64_t last_sync_seq;
  uint64_t last_sync_rx_ts_us;
  uint32_t last_sync_phy_tx_us;
  uint32_t last_sync_target_tx_us;
  uint16_t aw_seq;
  uint16_t tx_down_tu;   /* sync params: TU from target TX time to the next 64 TU slot */
  uint8_t last_next_ch;
  bool has_sync;
  uint16_t service_sui;
  uint32_t service_bitmap;
  uint16_t social_channel_map;
  char country_code[2];
  uint8_t chanseq[NW_AWDL_CHANSEQ_LEN];
  bool has_chanseq;
  bool has_election;
  bool has_service_params;
  struct nw_awdl_election_state election;
  uint64_t escalate_until_ms;
  bool has_ht_caps;
  bool has_vht_caps;
  uint8_t max_nss;
  uint8_t chan_width_mhz;
  uint8_t ht_caps[20];
  uint8_t vht_caps[14];
};

struct nw_awdl_proto_stats {
  uint32_t tx_psf;
  uint32_t tx_mif;
  uint32_t rx_psf;
  uint32_t rx_mif;
  uint32_t rx_malformed;
  uint32_t resync_count;
  uint32_t resync_suppressed;
  uint32_t elections_changed;
  uint32_t peers_added;
  uint32_t peers_expired;
  uint32_t escalations;
  uint32_t tx_data;
  uint32_t rx_data;
  uint32_t rx_data_dropped;
  /* Last peer sync params seen: AW sequence, TX down counter, next-AW channel, and the peer's own
   * sequence channel for AW (seq + 1) read with 4-AW slots (c4) and with 1-AW slots (c1). */
  uint16_t last_rx_aw_seq;
  uint16_t last_rx_tx_down;
  uint8_t last_rx_next_ch;
  uint8_t last_rx_c4;
  uint8_t last_rx_c1;
  uint8_t last_rx_our_ch;
  /* Slot alignment of received PSF/MIF frames, read with our slot clock before any resync: rx_align[k + 2] counts
   * frames whose channel the sender's own sequence puts in our slot + k (k = -2..+2); rx_slotq counts the AW of our
   * 64 TU slot each frame arrived in. A sender in step with us shows up at k = 0. */
  uint32_t rx_align[5];
  uint32_t rx_align_n;
  uint32_t rx_slotq[4];
  /* Sync parent drift per fresh parent frame (same parent): our AW position minus the parent's, signed (positive
   * when our clock runs ahead or the RX time stamp is late), the largest magnitude, and how many exceeded 8 ms. */
  int32_t resync_last_diff_us;
  uint32_t resync_max_abs_us;
  uint32_t resync_over_8ms;
  uint32_t resync_late_held;   /* fresh parent frames saying we run ahead (or stamped late), not adopted */
  uint32_t resync_ahead_shift; /* clock moved back after a full window of such frames */
  /* Observed raw phy_tx - target_tx (us) on sync frames: last, max in diag window, and count clamped > 8192 us. */
  uint32_t last_sync_delay_us;
  uint32_t max_sync_delay_us;
  uint32_t sync_delay_clamped;
};

struct nw_awdl_proto {
  bool enabled;
  bool sync_enabled;
  uint32_t oper_mode;
  uint8_t self_mac[6];
  uint8_t self_ipv6_ll[16];
  char country_code[2];
  char hostname[64]; /* ARPA (0x10) host label, at most 63 bytes; set from the board's 0x10 service TLV */
  uint16_t action_seq;
  uint16_t data_seq;
  uint16_t aw_seq;
  uint8_t presence_mode;
  bool omit_arpa;        /* diagnostic: leave the ARPA TLV out of MIFs */
  uint16_t omit_mask;    /* diagnostic: NW_AWDL_OMIT_* TLVs left out of PSF/MIF */
  bool vht80_enabled;          /* true 时在 PSF/MIF 通告 Opclass 128 + 2SS HT + VHT80 TLV 0x11 */
  bool suppress_ch6_in_xfer;   /* true 时在活跃单播锁频窗口内抑制 3/4 的 slot 8 ch6 切换 */
  bool hwdp_5g_lock;           /* bridge 置位：HWDP vdev 物理锁驻 5 GHz，空闲态也如实通告全 16 槽主社交信道（2026-12-10 5.07b） */
  uint32_t xfer_lock_freq_mhz;
  uint64_t xfer_lock_until_ms;

  /* 16-slot channel sequence (IEEE channel numbers; 0 = off/STA home). */
  uint8_t idle_chanseq[NW_AWDL_CHANSEQ_LEN];
  uint8_t active_chanseq[NW_AWDL_CHANSEQ_LEN];
  uint8_t configured_idle_chanseq[NW_AWDL_CHANSEQ_LEN];
  uint8_t configured_active_chanseq[NW_AWDL_CHANSEQ_LEN];
  bool custom_chanseq;
  uint32_t preferred_5g_freq_mhz;
  uint32_t configured_5g_freq_mhz;
  uint32_t current_slot_freq_mhz;
  uint64_t aw_epoch_us;  /* host time at which AW number aw_base started */
  uint64_t last_diff_rx_ts_us; /* RX time of the parent frame last counted in the resync drift stats */
  uint64_t sync_rx_seq;        /* monotonic counter incremented on each ingested TLV 0x04 sync frame */
  uint64_t last_diff_sync_seq; /* sync_rx_seq of the sync frame last evaluated for resync */
  /* Minimum-delay filter: window of fresh parent frames that all said we run ahead. */
  uint64_t ahead_win_start_ms;
  uint32_t ahead_win_min_us;
  uint16_t ahead_win_n;
  uint16_t lag_win_n;    /* consecutive fresh frames showing huge lag (diff < -1 AW) */
  bool has_master_sync;  /* true once initial AW epoch has been adopted for current master_addr */
  uint16_t aw_base;
  uint64_t last_psf_ms;
  uint64_t last_mif_ms;
  uint64_t escalate_until_ms;
  uint64_t data_burst_win_ms;
  uint8_t data_burst_count;

  struct nw_awdl_election_state election;
  struct nw_awdl_peer peers[NW_AWDL_MAX_PEERS];
  uint8_t peer_count;
  uint16_t service_sui;
  uint16_t service_tlv_len;
  uint16_t service_tlv_cursor;
  uint8_t service_tlvs[NW_AWDL_MAX_SERVICE_TLVS];
  struct nw_awdl_proto_stats stats;
};

/* ---- Lifecycle & Configuration ---- */
int nw_awdl_proto_init(struct nw_awdl_proto *proto, const uint8_t self_mac[6], uint64_t now_ms);
void nw_awdl_proto_set_enabled(struct nw_awdl_proto *proto, bool enabled, uint32_t oper_mode, uint64_t now_ms);
void nw_awdl_proto_set_vht80(struct nw_awdl_proto *proto, bool enable, bool suppress_ch6);
void nw_awdl_proto_set_country(struct nw_awdl_proto *proto, const char cc[2]);
int nw_awdl_proto_set_chanseq_mhz(struct nw_awdl_proto *proto, const uint16_t *freqs_mhz, size_t count);
int nw_awdl_proto_set_service_tlvs(struct nw_awdl_proto *proto, const uint8_t *tlvs, size_t len);
int nw_awdl_build_service_params_tlv(uint16_t sui, uint32_t values_bitmap,
                                     const uint8_t *values, uint8_t *out,
                                     size_t out_cap, size_t *out_len);
uint8_t nw_awdl_proto_master_channel(const struct nw_awdl_proto *proto);
uint8_t nw_awdl_proto_secondary_channel(const struct nw_awdl_proto *proto);

/* ---- Election & Schedule ---- */
/* Returns >0 if candidate a beats b, <0 if b beats a, 0 if equal. */
int nw_awdl_election_compare(const struct nw_awdl_election_state *a, const struct nw_awdl_election_state *b);
bool nw_awdl_proto_is_master(const struct nw_awdl_proto *proto);
bool nw_awdl_proto_is_escalated(const struct nw_awdl_proto *proto, uint64_t now_ms);
uint32_t nw_awdl_proto_slot_freq_mhz(const struct nw_awdl_proto *proto, uint8_t slot, uint64_t now_ms);
uint64_t nw_awdl_proto_aw_index(const struct nw_awdl_proto *proto, uint64_t now_us);
uint8_t nw_awdl_proto_slot_at(const struct nw_awdl_proto *proto, uint64_t now_us);
uint32_t nw_awdl_proto_current_freq_mhz(const struct nw_awdl_proto *proto, uint64_t now_ms);
uint32_t nw_awdl_proto_consecutive_slot_dwell_ms(const struct nw_awdl_proto *proto, uint64_t now_ms);
/* 计算从当前 64 TU 槽起连续同频（最多 max_slots 个槽）可合并的驻留毫秒数（[20, 540] ms）。 */
uint32_t nw_awdl_proto_multi_slot_dwell_ms(const struct nw_awdl_proto *proto, uint64_t now_ms, uint8_t max_slots);
/* Microseconds into the current 64 TU slot at host time now_us (0..65535). */
uint32_t nw_awdl_proto_slot_offset_us(const struct nw_awdl_proto *proto, uint64_t now_us);
/* Unclamped milliseconds remaining in the current 64 TU slot at host time now_us (0..66). */
uint32_t nw_awdl_proto_slot_remaining_ms(const struct nw_awdl_proto *proto, uint64_t now_us);
/* Channel (IEEE number) the peer's own sequence puts in our slot at now_us; 0 when unknown or off. */
uint8_t nw_awdl_proto_peer_chan_at(const struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_us);
/* True when a frame to da can be sent on freq_mhz at now_us: multicast, unknown peer, or peers without
 * any shared slot in our schedule are always ready; otherwise checks peer->chanseq at now_us and
 * (when strict_next_8ms is true) 8 ms later so bulk unicast TX does not cross a peer channel-hop boundary. */
bool nw_awdl_proto_peer_ready_on_chan_ex(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                         uint32_t freq_mhz, uint64_t now_us, bool strict_next_8ms);
bool nw_awdl_proto_peer_ready_on_chan(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                      uint32_t freq_mhz, uint64_t now_us);
bool nw_awdl_proto_ch6_active(const struct nw_awdl_proto *proto, uint64_t now_ms);

/* Inspect outgoing Ethernet/IPv6 frame; escalates to 5 GHz data slots on TCP SYN,
 * port 8770, mDNS, ICMPv6 NS/NA, QUIC Initial, large (> 512 B) data, or small-frame burst. */
bool nw_awdl_proto_note_tx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms);
/* Inspect inbound Ethernet/IPv6 frame; escalates on connection triggers (SYN/8770/mDNS/QUIC
 * Initial/ICMPv6 NS/NA) or large (> 512 B) inbound data, ignoring tiny keepalives. */
bool nw_awdl_proto_note_rx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms);

/* ---- RX Processing, Peer Expiry, & PSF/MIF Synthesis ---- */
/* 刷新已知邻居的最近活跃时间戳，避免高频单播数据期间误判过期。 */
void nw_awdl_proto_touch_peer(struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_ms);
int nw_awdl_proto_ingest_rx(struct nw_awdl_proto *proto, const struct nw_awdl_rx_meta *meta,
                            const uint8_t *frame, size_t len, uint64_t now_ms);
uint32_t nw_awdl_proto_expire_peers(struct nw_awdl_proto *proto, uint64_t now_ms);
void nw_awdl_proto_recompute_election(struct nw_awdl_proto *proto, uint64_t now_ms);

int nw_awdl_proto_build_psf(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len);
int nw_awdl_proto_build_mif(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len);

/* ---- AWDL Raw 802.11 Data Encap & RFC 1042 LLC/SNAP Unwrap ---- */
/* 将 LLC/SNAP(+AWDL 子头) 解封装为以太网帧，并按 IPv6/IPv4 长度精确剥除尾部硬件 FCS/填充。 */
int nw_awdl_llc_payload_to_eth(const uint8_t da[6], const uint8_t sa[6],
                               const uint8_t *llc, size_t llc_len,
                               uint8_t *out_eth, size_t out_cap, size_t *out_len);
int nw_awdl_data_encap(struct nw_awdl_proto *proto, const uint8_t *eth_frame, size_t eth_len,
                       uint8_t *out_dot11, size_t out_cap, size_t *out_len);
int nw_awdl_data_encap_qos(struct nw_awdl_proto *proto, const uint8_t *eth_frame, size_t eth_len,
                           uint8_t tid, uint8_t *out_dot11, size_t out_cap, size_t *out_len);
int nw_awdl_data_decap(const uint8_t *dot11_frame, size_t dot11_len,
                       uint8_t *out_eth, size_t out_cap, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* NW_AWDL_PROTO_H */
