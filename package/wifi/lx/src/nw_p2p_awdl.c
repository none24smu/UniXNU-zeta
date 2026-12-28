/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room WCN7850 multi-VDEV lifecycle, off-channel Remain-On-Channel (ROC)
 * state machine, and Apple AWDL Vendor-Specific Action frame TX/RX engine.
 * Freestanding C11; zero dynamic allocations; safe when P2P/AWDL is idle. */
#include "nw_p2p_awdl.h"
#include <linux/errno.h>
#include <linux/string.h>

const uint8_t nw_awdl_default_bssid[6] = { 0x00u, 0x25u, 0x00u, 0xffu, 0x94u, 0x73u };

static struct nw_awdl_rx_ring *g_active_rx_ring;

static uint16_t read_le16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p) {
  return (uint32_t)read_le16(p) | ((uint32_t)read_le16(p + 2) << 16);
}

static void write_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void write_le32(uint8_t *p, uint32_t v) {
  write_le16(p, (uint16_t)(v & 0xffffu));
  write_le16(p + 2, (uint16_t)((v >> 16) & 0xffffu));
}

static bool mac_is_zero(const uint8_t mac[6]) {
  return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u;
}

bool nw_p2p_mac_is_broadcast(const uint8_t mac[6]) {
  if (!mac) return false;
  return (mac[0] & mac[1] & mac[2] & mac[3] & mac[4] & mac[5]) == 0xffu;
}

bool nw_p2p_mac_is_valid_unicast(const uint8_t mac[6]) {
  if (!mac) return false;
  if (mac_is_zero(mac) || nw_p2p_mac_is_broadcast(mac)) return false;
  return (mac[0] & 0x01u) == 0u;
}

/* Derives a locally-administered unicast MAC for secondary slot 1..3.
 * Note: primary STA MAC on sheng may already carry the LAA bit (0x02).
 * Perturbing bits 2..3 by slot (1..3 -> 0x04/0x08/0x0c) while forcing
 * (out[0] & 0x03) == 0x02 guarantees out_mac is valid unicast LAA,
 * never equals primary_mac, and is unique across all secondary slots. */
int nw_p2p_derive_mac(const uint8_t primary_mac[6], uint8_t vdev_slot, uint8_t out_mac[6]) {
  if (!primary_mac || !out_mac) return -EINVAL;
  if (vdev_slot == 0u || vdev_slot >= NW_P2P_MAX_VDEVS) return -EINVAL;
  if (!nw_p2p_mac_is_valid_unicast(primary_mac)) return -EINVAL;

  memcpy(out_mac, primary_mac, 6u);
  out_mac[0] = (uint8_t)(((primary_mac[0] ^ (uint8_t)(vdev_slot << 2)) & 0xfcu) | 0x02u);
  return 0;
}

/* ---- STA Coexistence Guards ---- */

bool nw_p2p_sta_coex_allows_create(const struct nw_sta_coex_state *coex) {
  if (!coex) return false;
  return coex->radio_enabled && !coex->sleeping && !coex->scanning && !coex->authenticating;
}

bool nw_p2p_sta_coex_allows_roc(const struct nw_sta_coex_state *coex) {
  if (!coex) return false;
  return coex->radio_enabled && !coex->sleeping && !coex->scanning && !coex->authenticating;
}

/* ---- AWDL / WCN7850 Channel Helpers ---- */

bool nw_awdl_is_social_channel(uint32_t freq_mhz) {
  return freq_mhz == NW_AWDL_SOCIAL_CH_6_MHZ ||
         freq_mhz == NW_AWDL_SOCIAL_CH_44_MHZ ||
         freq_mhz == NW_AWDL_SOCIAL_CH_149_MHZ;
}

bool nw_awdl_is_supported_channel(uint32_t freq_mhz) {
  /* 2.4 GHz channels 1..11 (2412..2462 MHz, 5 MHz steps). */
  if (freq_mhz >= 2412u && freq_mhz <= 2462u && ((freq_mhz - 2412u) % 5u) == 0u)
    return true;
  /* 5 GHz UNII-1 non-DFS channels 36, 40, 44, 48. */
  if (freq_mhz == 5180u || freq_mhz == 5200u || freq_mhz == 5220u || freq_mhz == 5240u)
    return true;
  /* 5 GHz UNII-3 non-DFS channels 149, 153, 157, 161, 165. */
  if (freq_mhz == 5745u || freq_mhz == 5765u || freq_mhz == 5785u ||
      freq_mhz == 5805u || freq_mhz == 5825u)
    return true;
  return false;
}

static bool role_is_secondary(enum nw_vdev_role role) {
  return role == NW_VDEV_ROLE_P2P_DEVICE ||
         role == NW_VDEV_ROLE_AWDL ||
         role == NW_VDEV_ROLE_P2P_CLIENT ||
         role == NW_VDEV_ROLE_P2P_GO;
}

static bool role_is_p2p_device_class(enum nw_vdev_role role) {
  return role == NW_VDEV_ROLE_P2P_DEVICE || role == NW_VDEV_ROLE_AWDL;
}

static int role_to_wmi(enum nw_vdev_role role, uint32_t *wmi_type, uint32_t *wmi_subtype) {
  switch (role) {
  case NW_VDEV_ROLE_STA:
    *wmi_type = NW_WMI_VDEV_TYPE_STA;
    *wmi_subtype = NW_WMI_VDEV_SUBTYPE_NONE;
    return 0;
  case NW_VDEV_ROLE_P2P_DEVICE:
  case NW_VDEV_ROLE_AWDL:
    *wmi_type = NW_WMI_VDEV_TYPE_STA;
    *wmi_subtype = NW_WMI_VDEV_SUBTYPE_P2P_DEVICE;
    return 0;
  case NW_VDEV_ROLE_P2P_CLIENT:
    *wmi_type = NW_WMI_VDEV_TYPE_STA;
    *wmi_subtype = NW_WMI_VDEV_SUBTYPE_P2P_CLIENT;
    return 0;
  case NW_VDEV_ROLE_P2P_GO:
    *wmi_type = NW_WMI_VDEV_TYPE_AP;
    *wmi_subtype = NW_WMI_VDEV_SUBTYPE_P2P_GO;
    return 0;
  default:
    return -EINVAL;
  }
}

static int compute_wmi_phy_and_center(uint32_t freq_mhz, uint16_t bw_mhz,
                                      uint32_t *out_phy_mode, uint32_t *out_center1) {
  if (!nw_awdl_is_supported_channel(freq_mhz)) return -EINVAL;
  if (freq_mhz < 4900u) {
    if (bw_mhz != 20u) return -EINVAL;
    *out_phy_mode = NW_WMI_MODE_11NG_HT20;
    *out_center1 = freq_mhz;
    return 0;
  }
  switch (bw_mhz) {
  case 20u:
    *out_phy_mode = NW_WMI_MODE_11AX_HE20;
    *out_center1 = freq_mhz;
    return 0;
  case 40u:
    *out_phy_mode = NW_WMI_MODE_11AX_HE40;
    if (freq_mhz == 5180u || freq_mhz == 5200u) *out_center1 = 5190u;
    else if (freq_mhz == 5220u || freq_mhz == 5240u) *out_center1 = 5230u;
    else if (freq_mhz == 5745u || freq_mhz == 5765u) *out_center1 = 5755u;
    else if (freq_mhz == 5785u || freq_mhz == 5805u) *out_center1 = 5795u;
    else return -EINVAL; /* ch 165 is 20 MHz only */
    return 0;
  case 80u:
    *out_phy_mode = NW_WMI_MODE_11AX_HE80;
    if (freq_mhz >= 5180u && freq_mhz <= 5240u) *out_center1 = 5210u;
    else if (freq_mhz >= 5745u && freq_mhz <= 5805u) *out_center1 = 5775u;
    else return -EINVAL;
    return 0;
  default:
    return -EINVAL;
  }
}

/* ---- Multi-VDEV Table Lifecycle ---- */

int nw_vdev_table_init(struct nw_vdev_table *table, const uint8_t primary_mac[6], uint8_t pdev_id) {
  if (!table || !nw_p2p_mac_is_valid_unicast(primary_mac)) return -EINVAL;
  memset(table, 0, sizeof(*table));
  table->initialized = true;
  table->pdev_id = pdev_id;
  table->active_count = 1u;

  struct nw_vdev_entry *sta = &table->entries[NW_P2P_PRIMARY_VDEV_ID];
  sta->vdev_id = NW_P2P_PRIMARY_VDEV_ID;
  sta->role = NW_VDEV_ROLE_STA;
  sta->state = NW_VDEV_STATE_CREATED;
  sta->wmi_type = NW_WMI_VDEV_TYPE_STA;
  sta->wmi_subtype = NW_WMI_VDEV_SUBTYPE_NONE;
  memcpy(sta->mac, primary_mac, 6u);
  return 0;
}

void nw_vdev_set_primary_state(struct nw_vdev_table *table, bool started, uint32_t home_freq_mhz) {
  if (!table || !table->initialized) return;
  struct nw_vdev_entry *sta = &table->entries[NW_P2P_PRIMARY_VDEV_ID];
  sta->state = started ? NW_VDEV_STATE_STARTED : NW_VDEV_STATE_CREATED;
  sta->freq_mhz = started ? home_freq_mhz : 0u;
  sta->bandwidth_mhz = started ? 20u : 0u;
}

static bool vdev_mac_in_use(const struct nw_vdev_table *table, const uint8_t mac[6]) {
  for (uint8_t i = 0u; i < NW_P2P_MAX_VDEVS; i++) {
    if (table->entries[i].state != NW_VDEV_STATE_FREE &&
        memcmp(table->entries[i].mac, mac, 6u) == 0)
      return true;
  }
  return false;
}

int nw_vdev_create_secondary(struct nw_vdev_table *table, enum nw_vdev_role role,
                             const uint8_t *explicit_mac, const struct nw_sta_coex_state *coex,
                             uint8_t *out_vdev_id, struct nw_vdev_wmi_create_desc *out_desc) {
  if (!table || !table->initialized || !coex || !out_vdev_id || !out_desc) return -EINVAL;
  if (!role_is_secondary(role)) return -EINVAL;
  if (!coex->radio_enabled) return -ENETDOWN;
  if (coex->sleeping) return -EHOSTDOWN;
  if (!nw_p2p_sta_coex_allows_create(coex)) return -EBUSY;

  /* WCN7850 ath12k iface_combinations allows at most one P2P_DEVICE/AWDL VDEV. */
  if (role_is_p2p_device_class(role)) {
    for (uint8_t i = 1u; i < NW_P2P_MAX_VDEVS; i++) {
      if (table->entries[i].state != NW_VDEV_STATE_FREE &&
          role_is_p2p_device_class(table->entries[i].role))
        return -EEXIST;
    }
  }

  uint8_t slot = NW_P2P_VDEV_INVALID;
  for (uint8_t i = 1u; i < NW_P2P_MAX_VDEVS; i++) {
    if (table->entries[i].state == NW_VDEV_STATE_FREE) {
      slot = i;
      break;
    }
  }
  if (slot == NW_P2P_VDEV_INVALID) return -ENOSPC;

  uint8_t mac[6];
  if (explicit_mac) {
    if (!nw_p2p_mac_is_valid_unicast(explicit_mac)) return -EINVAL;
    memcpy(mac, explicit_mac, 6u);
  } else {
    int rc = nw_p2p_derive_mac(table->entries[NW_P2P_PRIMARY_VDEV_ID].mac, slot, mac);
    if (rc) return rc;
  }
  if (vdev_mac_in_use(table, mac)) return -EADDRINUSE;

  uint32_t wmi_type = 0u, wmi_subtype = 0u;
  int rc = role_to_wmi(role, &wmi_type, &wmi_subtype);
  if (rc) return rc;

  struct nw_vdev_entry *entry = &table->entries[slot];
  memset(entry, 0, sizeof(*entry));
  entry->vdev_id = slot;
  entry->role = role;
  entry->state = NW_VDEV_STATE_CREATED;
  entry->wmi_type = wmi_type;
  entry->wmi_subtype = wmi_subtype;
  memcpy(entry->mac, mac, 6u);
  table->active_count++;

  memset(out_desc, 0, sizeof(*out_desc));
  out_desc->vdev_id = slot;
  out_desc->pdev_id = table->pdev_id;
  out_desc->wmi_type = wmi_type;
  out_desc->wmi_subtype = wmi_subtype;
  /* WCN7850 is 2x2 DBS capable on both 2.4 GHz and 5 GHz bands. */
  out_desc->tx_streams_2g = 2u;
  out_desc->rx_streams_2g = 2u;
  out_desc->tx_streams_5g = 2u;
  out_desc->rx_streams_5g = 2u;
  memcpy(out_desc->mac, mac, 6u);

  *out_vdev_id = slot;
  return 0;
}

int nw_vdev_start(struct nw_vdev_table *table, uint8_t vdev_id, uint32_t freq_mhz, uint16_t bw_mhz,
                  const struct nw_sta_coex_state *coex, struct nw_vdev_wmi_start_desc *out_desc) {
  if (!table || !table->initialized || !coex || !out_desc) return -EINVAL;
  if (vdev_id == NW_P2P_PRIMARY_VDEV_ID) return -EPERM;
  if (vdev_id >= NW_P2P_MAX_VDEVS) return -EINVAL;
  if (!coex->radio_enabled) return -ENETDOWN;
  if (!nw_p2p_sta_coex_allows_roc(coex)) return -EBUSY;

  struct nw_vdev_entry *entry = &table->entries[vdev_id];
  if (entry->state == NW_VDEV_STATE_FREE) return -ENOENT;
  if (entry->state != NW_VDEV_STATE_CREATED) return -EBUSY;

  uint32_t phy_mode = 0u, center1 = 0u;
  int rc = compute_wmi_phy_and_center(freq_mhz, bw_mhz, &phy_mode, &center1);
  if (rc) return rc;

  entry->state = NW_VDEV_STATE_STARTED;
  entry->freq_mhz = freq_mhz;
  entry->bandwidth_mhz = bw_mhz;

  memset(out_desc, 0, sizeof(*out_desc));
  out_desc->vdev_id = vdev_id;
  out_desc->freq_mhz = freq_mhz;
  out_desc->center_freq1_mhz = center1;
  out_desc->bandwidth_mhz = bw_mhz;
  out_desc->beacon_interval = 100u;
  out_desc->dtim_period = 1u;
  out_desc->phy_mode = phy_mode;
  out_desc->passive = false;
  out_desc->max_power_dbm = 20;
  out_desc->max_reg_power_dbm = 20;
  return 0;
}

int nw_vdev_stop(struct nw_vdev_table *table, uint8_t vdev_id, struct nw_vdev_wmi_stop_desc *out_desc) {
  if (!table || !table->initialized || !out_desc) return -EINVAL;
  if (vdev_id == NW_P2P_PRIMARY_VDEV_ID) return -EPERM;
  if (vdev_id >= NW_P2P_MAX_VDEVS) return -EINVAL;

  struct nw_vdev_entry *entry = &table->entries[vdev_id];
  if (entry->state == NW_VDEV_STATE_FREE) return -ENOENT;
  if (entry->state != NW_VDEV_STATE_STARTED) return -EINVAL;

  entry->state = NW_VDEV_STATE_STOPPING;
  out_desc->vdev_id = vdev_id;
  return 0;
}

int nw_vdev_stop_complete(struct nw_vdev_table *table, uint8_t vdev_id) {
  if (!table || !table->initialized) return -EINVAL;
  if (vdev_id == NW_P2P_PRIMARY_VDEV_ID) return -EPERM;
  if (vdev_id >= NW_P2P_MAX_VDEVS) return -EINVAL;

  struct nw_vdev_entry *entry = &table->entries[vdev_id];
  if (entry->state != NW_VDEV_STATE_STOPPING) return -EINVAL;

  entry->state = NW_VDEV_STATE_CREATED;
  entry->freq_mhz = 0u;
  entry->bandwidth_mhz = 0u;
  return 0;
}

int nw_vdev_delete(struct nw_vdev_table *table, uint8_t vdev_id, struct nw_vdev_wmi_delete_desc *out_desc) {
  if (!table || !table->initialized || !out_desc) return -EINVAL;
  if (vdev_id == NW_P2P_PRIMARY_VDEV_ID) return -EPERM;
  if (vdev_id >= NW_P2P_MAX_VDEVS) return -EINVAL;

  struct nw_vdev_entry *entry = &table->entries[vdev_id];
  if (entry->state == NW_VDEV_STATE_FREE) return -ENOENT;
  if (entry->state != NW_VDEV_STATE_CREATED) return -EBUSY;

  memset(entry, 0, sizeof(*entry));
  if (table->active_count > 1u) table->active_count--;
  out_desc->vdev_id = vdev_id;
  return 0;
}

int nw_vdev_delete_guarded(struct nw_vdev_table *table, const struct nw_roc_engine *roc,
                           uint8_t vdev_id, struct nw_vdev_wmi_delete_desc *out_desc) {
  if (roc && roc->state != NW_ROC_IDLE && roc->vdev_id == vdev_id) return -EBUSY;
  return nw_vdev_delete(table, vdev_id, out_desc);
}

const struct nw_vdev_entry *nw_vdev_get(const struct nw_vdev_table *table, uint8_t vdev_id) {
  if (!table || !table->initialized || vdev_id >= NW_P2P_MAX_VDEVS) return NULL;
  if (table->entries[vdev_id].state == NW_VDEV_STATE_FREE) return NULL;
  return &table->entries[vdev_id];
}

const struct nw_vdev_entry *nw_vdev_find_by_role(const struct nw_vdev_table *table, enum nw_vdev_role role) {
  if (!table || !table->initialized || role == NW_VDEV_ROLE_NONE) return NULL;
  for (uint8_t i = 0u; i < NW_P2P_MAX_VDEVS; i++) {
    if (table->entries[i].state != NW_VDEV_STATE_FREE && table->entries[i].role == role)
      return &table->entries[i];
  }
  return NULL;
}

/* ---- Off-Channel Remain-On-Channel (ROC) State Machine ---- */

static bool time_reached(uint64_t now_ms, uint64_t deadline_ms) {
  return (int64_t)(now_ms - deadline_ms) >= 0;
}

void nw_roc_init(struct nw_roc_engine *roc, const struct nw_roc_ops *ops, void *ctx) {
  if (!roc) return;
  memset(roc, 0, sizeof(*roc));
  roc->vdev_id = NW_P2P_VDEV_INVALID;
  roc->next_cookie = 1u;
  if (ops) roc->ops = *ops;
  roc->ops_ctx = ctx;
}

void nw_roc_set_sw_timeout_grace(struct nw_roc_engine *roc, uint32_t grace_ms) {
  if (!roc) return;
  roc->sw_timeout_grace_ms = grace_ms;
}

int nw_roc_request(struct nw_roc_engine *roc, const struct nw_vdev_table *vdevs,
                   const struct nw_sta_coex_state *coex, uint8_t vdev_id,
                   uint32_t freq_mhz, uint32_t dwell_ms, uint64_t now_ms,
                   uint64_t *out_cookie) {
  if (!roc || !vdevs || !coex || !out_cookie) return -EINVAL;
  if (dwell_ms < NW_ROC_MIN_DWELL_MS || dwell_ms > NW_ROC_MAX_DWELL_MS) {
    roc->stats.rejections++;
    return -EINVAL;
  }
  if (!nw_awdl_is_supported_channel(freq_mhz)) {
    roc->stats.rejections++;
    return -EINVAL;
  }
  const struct nw_vdev_entry *vdev = nw_vdev_get(vdevs, vdev_id);
  if (!vdev || !role_is_secondary(vdev->role) || vdev->state == NW_VDEV_STATE_STOPPING) {
    roc->stats.rejections++;
    return -EINVAL;
  }
  if (!coex->radio_enabled) {
    roc->stats.rejections++;
    return -ENETDOWN;
  }
  if (!nw_p2p_sta_coex_allows_roc(coex)) {
    roc->stats.rejections++;
    return -EBUSY;
  }
  if (roc->state != NW_ROC_IDLE) {
    roc->stats.rejections++;
    return -EBUSY;
  }

  uint64_t cookie = roc->next_cookie++;
  if (roc->next_cookie == 0u) roc->next_cookie = 1u;

  struct nw_roc_wmi_scan_desc desc;
  memset(&desc, 0, sizeof(desc));
  desc.vdev_id = vdev_id;
  desc.scan_id = NW_ROC_SCAN_ID_BASE | (uint32_t)(cookie & 0xffffu);
  desc.freq_mhz = freq_mhz;
  desc.dwell_ms = dwell_ms;
  desc.max_scan_time_ms = NW_ROC_MAX_DWELL_MS * 2u;
  desc.passive = true;

  if (roc->ops.start_hw_roc) {
    int rc = roc->ops.start_hw_roc(roc->ops_ctx, &desc);
    if (rc) {
      roc->stats.rejections++;
      return rc;
    }
  }

  roc->state = NW_ROC_STARTING;
  roc->vdev_id = vdev_id;
  roc->cookie = cookie;
  roc->scan_id = desc.scan_id;
  roc->target_freq_mhz = freq_mhz;
  roc->home_freq_mhz = coex->connected ? coex->home_freq_mhz : 0u;
  roc->dwell_ms = dwell_ms;
  roc->requested_at_ms = now_ms;
  roc->on_channel_at_ms = 0u;
  roc->deadline_ms = now_ms + NW_ROC_START_TIMEOUT_MS;
  roc->cancel_reason = NW_ROC_END_NONE;
  roc->stats.starts++;

  *out_cookie = cookie;
  return 0;
}

int nw_roc_on_foreign_chan(struct nw_roc_engine *roc, uint32_t freq_mhz, uint64_t now_ms) {
  if (!roc) return -EINVAL;
  if (roc->state != NW_ROC_STARTING || freq_mhz != roc->target_freq_mhz) return -EINVAL;

  roc->state = NW_ROC_ON_CHANNEL;
  roc->on_channel_at_ms = now_ms;
  roc->deadline_ms = now_ms + (uint64_t)roc->dwell_ms + (uint64_t)roc->sw_timeout_grace_ms;

  if (roc->ops.on_ready)
    roc->ops.on_ready(roc->ops_ctx, roc->cookie, roc->target_freq_mhz, roc->dwell_ms);
  return 0;
}

void nw_roc_clamp_dwell(struct nw_roc_engine *roc, uint32_t max_remain_ms, uint64_t now_ms) {
  if (!roc || roc->state != NW_ROC_ON_CHANNEL) return;
  if (max_remain_ms < roc->dwell_ms) {
    roc->dwell_ms = max_remain_ms;
  }
  uint64_t max_dl = now_ms + (uint64_t)max_remain_ms + (uint64_t)roc->sw_timeout_grace_ms;
  if (time_reached(roc->deadline_ms, max_dl)) {
    roc->deadline_ms = max_dl;
  }
}

static int roc_begin_stop(struct nw_roc_engine *roc, enum nw_roc_end_reason reason) {
  if (roc->state == NW_ROC_IDLE) return -ENOENT;
  if (roc->state == NW_ROC_CANCELLING) {
    /* Preserve higher-priority sleep preemption reason if already cancelling. */
    if (reason == NW_ROC_END_PREEMPT_SLEEP) roc->cancel_reason = reason;
    return 0;
  }

  roc->state = NW_ROC_CANCELLING;
  roc->cancel_reason = reason;
  if (reason == NW_ROC_END_EXPIRED) roc->stats.expiries++;
  else if (reason == NW_ROC_END_CANCELLED) roc->stats.cancellations++;
  else if (reason == NW_ROC_END_START_TIMEOUT) roc->stats.start_timeouts++;
  else if (reason == NW_ROC_END_PREEMPT_SCAN ||
           reason == NW_ROC_END_PREEMPT_ROAM ||
           reason == NW_ROC_END_PREEMPT_SLEEP)
    roc->stats.preemptions++;

  if (roc->ops.stop_hw_roc)
    return roc->ops.stop_hw_roc(roc->ops_ctx, roc->vdev_id, roc->scan_id);
  return 0;
}

uint32_t nw_roc_next_wait_ms(const struct nw_roc_engine *roc, uint64_t now_ms) {
  if (!roc) return UINT32_MAX;
  if (roc->state != NW_ROC_STARTING && roc->state != NW_ROC_ON_CHANNEL)
    return UINT32_MAX;
  if (time_reached(now_ms, roc->deadline_ms)) return 0u;
  uint64_t diff = roc->deadline_ms - now_ms;
  return diff > (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)diff;
}

uint32_t nw_roc_tick(struct nw_roc_engine *roc, uint64_t now_ms) {
  if (!roc) return UINT32_MAX;
  if (roc->state == NW_ROC_STARTING) {
    if (time_reached(now_ms, roc->deadline_ms)) {
      (void)roc_begin_stop(roc, NW_ROC_END_START_TIMEOUT);
      return UINT32_MAX;
    }
    return nw_roc_next_wait_ms(roc, now_ms);
  }
  if (roc->state == NW_ROC_ON_CHANNEL) {
    if (time_reached(now_ms, roc->deadline_ms)) {
      (void)roc_begin_stop(roc, NW_ROC_END_EXPIRED);
      return UINT32_MAX;
    }
    return nw_roc_next_wait_ms(roc, now_ms);
  }
  return UINT32_MAX;
}

int nw_roc_cancel(struct nw_roc_engine *roc, uint64_t cookie, enum nw_roc_end_reason reason) {
  if (!roc) return -EINVAL;
  if (roc->state == NW_ROC_IDLE) return -ENOENT;
  if (cookie != 0u && cookie != roc->cookie) return -ENOENT;
  if (reason == NW_ROC_END_NONE) reason = NW_ROC_END_CANCELLED;
  return roc_begin_stop(roc, reason);
}

int nw_roc_preempt(struct nw_roc_engine *roc, enum nw_roc_end_reason reason) {
  if (!roc) return -EINVAL;
  if (roc->state == NW_ROC_IDLE) return 0;
  if (reason == NW_ROC_END_NONE) reason = NW_ROC_END_PREEMPT_SCAN;
  return roc_begin_stop(roc, reason);
}

void nw_roc_on_scan_complete(struct nw_roc_engine *roc, bool fw_error) {
  if (!roc || roc->state == NW_ROC_IDLE) return;

  uint64_t cookie = roc->cookie;
  uint32_t target_freq = roc->target_freq_mhz;
  uint32_t home_freq = roc->home_freq_mhz;
  enum nw_roc_end_reason reason = roc->cancel_reason;

  if (reason == NW_ROC_END_NONE) {
    if (fw_error) {
      reason = NW_ROC_END_FW_ERROR;
      roc->stats.fw_errors++;
    } else {
      reason = NW_ROC_END_EXPIRED;
      roc->stats.expiries++;
    }
  }

  /* Reset to IDLE before callback so callers may safely schedule the next ROC. */
  roc->state = NW_ROC_IDLE;
  roc->vdev_id = NW_P2P_VDEV_INVALID;
  roc->cookie = 0u;
  roc->scan_id = 0u;
  roc->target_freq_mhz = 0u;
  roc->home_freq_mhz = 0u;
  roc->dwell_ms = 0u;
  roc->requested_at_ms = 0u;
  roc->on_channel_at_ms = 0u;
  roc->deadline_ms = 0u;
  roc->cancel_reason = NW_ROC_END_NONE;
  roc->stats.completions++;

  if (roc->ops.on_ended)
    roc->ops.on_ended(roc->ops_ctx, cookie, target_freq, home_freq, reason);
}

uint32_t nw_roc_remaining_dwell_ms(const struct nw_roc_engine *roc, uint64_t now_ms) {
  if (!roc || roc->state != NW_ROC_ON_CHANNEL) return 0u;
  uint64_t hw_end = roc->on_channel_at_ms + (uint64_t)roc->dwell_ms;
  if (time_reached(now_ms, hw_end)) return 0u;
  uint64_t diff = hw_end - now_ms;
  return diff > (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)diff;
}

bool nw_roc_can_tx_offchan(const struct nw_roc_engine *roc, uint8_t vdev_id, uint32_t freq_mhz) {
  if (!roc) return false;
  return roc->state == NW_ROC_ON_CHANNEL &&
         roc->vdev_id == vdev_id &&
         roc->target_freq_mhz == freq_mhz;
}

bool nw_roc_can_tx_offchan_with_margin(const struct nw_roc_engine *roc, uint8_t vdev_id,
                                       uint32_t freq_mhz, uint64_t now_ms,
                                       uint32_t min_remain_ms) {
  if (!nw_roc_can_tx_offchan(roc, vdev_id, freq_mhz)) return false;
  return nw_roc_remaining_dwell_ms(roc, now_ms) >= min_remain_ms;
}

/* ---- Apple AWDL Vendor-Specific Action Frame TX Builder & RX Classifier ---- */

int nw_awdl_validate_tlvs(const uint8_t *tlvs, size_t len, uint16_t *out_count) {
  if (len > 0u && !tlvs) return -EINVAL;
  size_t offset = 0u;
  uint16_t count = 0u;

  while (offset < len) {
    if (len - offset < NW_AWDL_TLV_HDR_LEN) return -EINVAL;
    uint16_t tlv_len = read_le16(tlvs + offset + 1u);
    offset += NW_AWDL_TLV_HDR_LEN;
    if ((size_t)tlv_len > len - offset) return -EINVAL;
    offset += (size_t)tlv_len;
    count++;
  }
  if (out_count) *out_count = count;
  return 0;
}

static bool awdl_subtype_valid(uint8_t subtype) {
  return subtype == NW_AWDL_SUBTYPE_PSF || subtype == NW_AWDL_SUBTYPE_MIF;
}

int nw_awdl_build_action_frame(const struct nw_awdl_action_tx_params *params,
                               uint8_t *out_buf, size_t out_cap, size_t *out_len) {
  if (!params || !out_buf || !out_len) return -EINVAL;
  if (!nw_p2p_mac_is_valid_unicast(params->sa)) return -EINVAL;
  if (mac_is_zero(params->da)) return -EINVAL;
  if (!awdl_subtype_valid(params->subtype)) return -EINVAL;
  if (params->tlv_len > 0u && !params->tlv_payload) return -EINVAL;

  uint8_t version = params->version ? params->version : NW_AWDL_VERSION_1_0;
  if ((version >> 4) != 1u) return -EINVAL;

  if (params->tlv_len > NW_AWDL_MAX_FRAME_LEN - NW_AWDL_MIN_ACTION_FRAME_LEN)
    return -EMSGSIZE;
  size_t total = NW_AWDL_MIN_ACTION_FRAME_LEN + params->tlv_len;
  if (total > out_cap) return -ENOBUFS;

  if (params->tlv_len > 0u && nw_awdl_validate_tlvs(params->tlv_payload, params->tlv_len, NULL))
    return -EINVAL;

  const uint8_t *bssid = mac_is_zero(params->bssid) ? nw_awdl_default_bssid : params->bssid;

  /* 24-byte IEEE 802.11 Management Action header */
  write_le16(out_buf + 0u, NW_IEEE80211_FC_MGMT_ACTION);
  write_le16(out_buf + 2u, 0u);
  memcpy(out_buf + 4u, params->da, 6u);
  memcpy(out_buf + 10u, params->sa, 6u);
  memcpy(out_buf + 16u, bssid, 6u);
  write_le16(out_buf + 22u, (uint16_t)((params->seq_num & 0x0fffu) << 4));

  /* 4-byte Vendor-Specific Action prefix: Category 0x7F + Apple OUI 00:17:F2 */
  out_buf[24u] = NW_WLAN_CATEGORY_VENDOR_SPEC;
  out_buf[25u] = NW_AWDL_OUI_0;
  out_buf[26u] = NW_AWDL_OUI_1;
  out_buf[27u] = NW_AWDL_OUI_2;

  /* 12-byte Apple AWDL Action Frame header */
  out_buf[28u] = NW_AWDL_ACTION_TYPE;
  out_buf[29u] = version;
  out_buf[30u] = params->subtype;
  out_buf[31u] = 0u; /* reserved */
  write_le32(out_buf + 32u, params->phy_tx_time_us);
  write_le32(out_buf + 36u, params->target_tx_time_us);

  if (params->tlv_len > 0u && params->tlv_payload != out_buf + NW_AWDL_MIN_ACTION_FRAME_LEN)
    memmove(out_buf + NW_AWDL_MIN_ACTION_FRAME_LEN, params->tlv_payload, params->tlv_len);

  *out_len = total;
  return 0;
}

int nw_awdl_wrap_raw_action_frame(const uint8_t *da, const uint8_t sa[6],
                                  const uint8_t *bssid, uint16_t seq_num,
                                  const uint8_t *action_body, size_t body_len,
                                  uint8_t *out_buf, size_t out_cap, size_t *out_len) {
  static const uint8_t bcast[6] = { 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu };
  if (!sa || !nw_p2p_mac_is_valid_unicast(sa) || !action_body || !out_buf || !out_len)
    return -EINVAL;
  if (body_len < NW_AWDL_VENDOR_HDR_LEN + NW_AWDL_FIXED_BODY_LEN)
    return -EINVAL;
  if (body_len > NW_AWDL_MAX_FRAME_LEN - NW_IEEE80211_HDR_LEN)
    return -EMSGSIZE;
  if (action_body[0] != NW_WLAN_CATEGORY_VENDOR_SPEC ||
      action_body[1] != NW_AWDL_OUI_0 ||
      action_body[2] != NW_AWDL_OUI_1 ||
      action_body[3] != NW_AWDL_OUI_2 ||
      action_body[4] != NW_AWDL_ACTION_TYPE ||
      action_body[5] == 0u)
    return -EINVAL;

  size_t total = NW_IEEE80211_HDR_LEN + body_len;
  if (total > out_cap) return -ENOBUFS;

  const uint8_t *use_da = (!da || mac_is_zero(da)) ? bcast : da;
  const uint8_t *use_bssid = (!bssid || mac_is_zero(bssid)) ? nw_awdl_default_bssid : bssid;

  if (action_body != out_buf + NW_IEEE80211_HDR_LEN)
    memmove(out_buf + NW_IEEE80211_HDR_LEN, action_body, body_len);

  write_le16(out_buf + 0u, NW_IEEE80211_FC_MGMT_ACTION);
  write_le16(out_buf + 2u, 0u);
  memcpy(out_buf + 4u, use_da, 6u);
  memcpy(out_buf + 10u, sa, 6u);
  memcpy(out_buf + 16u, use_bssid, 6u);
  write_le16(out_buf + 22u, (uint16_t)((seq_num & 0x0fffu) << 4));

  *out_len = total;
  return 0;
}

int nw_awdl_prepare_mgmt_tx(const struct nw_vdev_table *vdevs, const struct nw_roc_engine *roc,
                            uint8_t vdev_id, uint32_t freq_mhz,
                            const struct nw_awdl_action_tx_params *params,
                            uint8_t *frame_buf, size_t frame_cap,
                            struct nw_mgmt_tx_desc *out_desc) {
  if (!vdevs || !params || !frame_buf || !out_desc) return -EINVAL;
  const struct nw_vdev_entry *vdev = nw_vdev_get(vdevs, vdev_id);
  if (!vdev || !role_is_secondary(vdev->role) || vdev->state == NW_VDEV_STATE_STOPPING)
    return -EINVAL;
  if (!nw_awdl_is_supported_channel(freq_mhz)) return -EINVAL;

  bool offchan = nw_roc_can_tx_offchan(roc, vdev_id, freq_mhz);
  bool on_vdev_chan = (vdev->state == NW_VDEV_STATE_STARTED && vdev->freq_mhz == freq_mhz);
  if (!offchan && !on_vdev_chan) return -EBUSY;

  size_t frame_len = 0u;
  int rc = nw_awdl_build_action_frame(params, frame_buf, frame_cap, &frame_len);
  if (rc) return rc;

  memset(out_desc, 0, sizeof(*out_desc));
  out_desc->vdev_id = vdev_id;
  out_desc->chan_freq_mhz = freq_mhz;
  out_desc->frame_len = (uint32_t)frame_len;
  out_desc->offchan = offchan;
  out_desc->no_ack = nw_p2p_mac_is_broadcast(params->da) || ((params->da[0] & 0x01u) != 0u);
  out_desc->no_cck = true;
  return 0;
}

static bool fc_is_mgmt_action(uint16_t fc) {
  if ((fc & NW_IEEE80211_FCTL_FTYPE_MASK) != NW_IEEE80211_FCTL_FTYPE_MGMT)
    return false;
  uint16_t stype = fc & NW_IEEE80211_FCTL_STYPE_MASK;
  return stype == NW_IEEE80211_FCTL_STYPE_ACTION ||
         stype == NW_IEEE80211_FCTL_STYPE_ACTION_NOACK;
}

static bool frame_has_apple_awdl_prefix(const uint8_t *frame, size_t len) {
  if (!frame || len < 29u) return false;
  uint16_t fc = read_le16(frame);
  if (!fc_is_mgmt_action(fc))
    return false;
  return frame[24u] == NW_WLAN_CATEGORY_VENDOR_SPEC &&
         frame[25u] == NW_AWDL_OUI_0 &&
         frame[26u] == NW_AWDL_OUI_1 &&
         frame[27u] == NW_AWDL_OUI_2 &&
         frame[28u] == NW_AWDL_ACTION_TYPE;
}

int nw_awdl_is_action_frame(const uint8_t *frame, size_t len) {
  if (!frame || len < NW_AWDL_MIN_ACTION_FRAME_LEN || len > NW_AWDL_MAX_FRAME_LEN)
    return 0;
  uint16_t fc = read_le16(frame);
  if (fc & NW_IEEE80211_FCTL_PROTECTED) return 0;
  if (!frame_has_apple_awdl_prefix(frame, len)) return 0;
  return frame[29u] != 0u ? 1 : 0;
}

enum nw_mgmt_rx_class nw_awdl_classify_rx_frame(const uint8_t *frame, size_t len,
                                                uint32_t freq_mhz, int8_t rssi_dbm,
                                                uint64_t rx_ts_us,
                                                struct nw_awdl_rx_meta *out_meta) {
  if (!frame || len < NW_IEEE80211_HDR_LEN) return NW_MGMT_RX_MALFORMED;

  uint16_t fc = read_le16(frame);
  if (!fc_is_mgmt_action(fc))
    return NW_MGMT_RX_OTHER;

  /* Management Action frame must carry at least the 1-byte Category field. */
  if (len < NW_IEEE80211_HDR_LEN + 1u)
    return NW_MGMT_RX_MALFORMED;

  if (frame[24u] != NW_WLAN_CATEGORY_VENDOR_SPEC)
    return NW_MGMT_RX_OTHER;

  /* Vendor-Specific Action frame must carry Category (1) + OUI (3). */
  if (len < NW_IEEE80211_HDR_LEN + NW_AWDL_VENDOR_HDR_LEN)
    return NW_MGMT_RX_MALFORMED;

  if (frame[25u] != NW_AWDL_OUI_0 ||
      frame[26u] != NW_AWDL_OUI_1 ||
      frame[27u] != NW_AWDL_OUI_2)
    return NW_MGMT_RX_OTHER;

  /* Protected AWDL Action frames are invalid (AWDL PSF/MIF are unencrypted). */
  if (fc & NW_IEEE80211_FCTL_PROTECTED)
    return NW_MGMT_RX_MALFORMED;

  if (len < NW_IEEE80211_HDR_LEN + NW_AWDL_VENDOR_HDR_LEN + 1u)
    return NW_MGMT_RX_MALFORMED;

  /* Non-AWDL Apple Vendor-Specific Action frames (type != 0x08) are left untouched. */
  if (frame[28u] != NW_AWDL_ACTION_TYPE)
    return NW_MGMT_RX_OTHER;

  if (len < NW_AWDL_MIN_ACTION_FRAME_LEN || len > NW_AWDL_MAX_FRAME_LEN)
    return NW_MGMT_RX_MALFORMED;

  const uint8_t *da = frame + 4u;
  const uint8_t *sa = frame + 10u;
  const uint8_t *bssid = frame + 16u;
  if (!nw_p2p_mac_is_valid_unicast(sa) || mac_is_zero(da))
    return NW_MGMT_RX_MALFORMED;

  uint8_t version = frame[29u];
  uint8_t subtype = frame[30u];
  /* Matches macOS 27.3 IO80211AWDLPeerManager::actionFrameHasCorrectOUI:
   * accept any non-zero AWDL version and all Apple AWDL action subtypes
   * (PSF=0, MIF=3, and auxiliary service/OOB action subtypes). */
  if (version == 0u)
    return NW_MGMT_RX_MALFORMED;

  size_t tlv_len = len - NW_AWDL_MIN_ACTION_FRAME_LEN;
  uint16_t tlv_count = 0u;
  if (tlv_len > 0u && nw_awdl_validate_tlvs(frame + NW_AWDL_MIN_ACTION_FRAME_LEN, tlv_len, &tlv_count))
    return NW_MGMT_RX_MALFORMED;

  if (out_meta) {
    memset(out_meta, 0, sizeof(*out_meta));
    out_meta->freq_mhz = freq_mhz;
    out_meta->rssi_dbm = rssi_dbm;
    out_meta->rx_ts_us = rx_ts_us;
    out_meta->phy_tx_time_us = read_le32(frame + 32u);
    out_meta->target_tx_time_us = read_le32(frame + 36u);
    out_meta->seq_num = (uint16_t)(read_le16(frame + 22u) >> 4);
    memcpy(out_meta->da, da, 6u);
    memcpy(out_meta->sa, sa, 6u);
    memcpy(out_meta->bssid, bssid, 6u);
    out_meta->awdl_version = version;
    out_meta->awdl_subtype = subtype;
    out_meta->tlv_offset = NW_AWDL_MIN_ACTION_FRAME_LEN;
    out_meta->tlv_len = (uint16_t)tlv_len;
    out_meta->tlv_count = tlv_count;
  }

  if (subtype == NW_AWDL_SUBTYPE_PSF) return NW_MGMT_RX_AWDL_PSF;
  if (subtype == NW_AWDL_SUBTYPE_MIF) return NW_MGMT_RX_AWDL_MIF;
  return NW_MGMT_RX_AWDL_ACTION;
}

/* ---- Bounded RX Ring & Default-Off Global Hook ---- */

void nw_awdl_rx_ring_init(struct nw_awdl_rx_ring *ring, nw_awdl_rx_callback cb, void *ctx) {
  if (!ring) return;
  memset(ring, 0, sizeof(*ring));
  ring->callback = cb;
  ring->callback_ctx = ctx;
}

void nw_awdl_rx_ring_set_enabled(struct nw_awdl_rx_ring *ring, bool enabled) {
  if (!ring) return;
  ring->enabled = enabled;
}

void nw_awdl_rx_ring_flush(struct nw_awdl_rx_ring *ring) {
  if (!ring) return;
  ring->head = 0u;
  ring->tail = 0u;
  ring->count = 0u;
  ring->dedup_next = 0u;
  memset(ring->dedup, 0, sizeof(ring->dedup));
}

uint32_t nw_awdl_rx_ring_count(const struct nw_awdl_rx_ring *ring) {
  return ring ? ring->count : 0u;
}

static bool awdl_rx_ring_is_dup(struct nw_awdl_rx_ring *ring, const struct nw_awdl_rx_meta *meta) {
  for (uint8_t i = 0u; i < NW_AWDL_RX_DEDUP_SLOTS; i++) {
    const struct nw_awdl_rx_dedup_entry *e = &ring->dedup[i];
    if (!e->valid) continue;
    if (e->seq_num == meta->seq_num &&
        e->subtype == meta->awdl_subtype &&
        e->phy_tx_time_us == meta->phy_tx_time_us &&
        memcmp(e->sa, meta->sa, 6u) == 0 &&
        meta->rx_ts_us >= e->rx_ts_us &&
        (meta->rx_ts_us - e->rx_ts_us) < NW_AWDL_RX_DEDUP_WINDOW_US) {
      return true;
    }
  }
  struct nw_awdl_rx_dedup_entry *dst = &ring->dedup[ring->dedup_next];
  dst->valid = true;
  memcpy(dst->sa, meta->sa, 6u);
  dst->seq_num = meta->seq_num;
  dst->subtype = meta->awdl_subtype;
  dst->phy_tx_time_us = meta->phy_tx_time_us;
  dst->rx_ts_us = meta->rx_ts_us;
  ring->dedup_next = (uint8_t)((ring->dedup_next + 1u) % NW_AWDL_RX_DEDUP_SLOTS);
  return false;
}

enum nw_mgmt_rx_class nw_awdl_rx_ring_ingest(struct nw_awdl_rx_ring *ring,
                                             const uint8_t *frame, size_t len,
                                             uint32_t freq_mhz, int8_t rssi_dbm,
                                             uint64_t rx_ts_us) {
  if (!ring || !ring->enabled) return NW_MGMT_RX_OTHER;

  ring->stats.rx_mgmt_total++;
  if (frame && len >= NW_IEEE80211_HDR_LEN) {
    uint16_t fc = read_le16(frame);
    if (fc_is_mgmt_action(fc)) {
      ring->stats.rx_mgmt_action++;
      if (len >= NW_IEEE80211_HDR_LEN + NW_AWDL_VENDOR_HDR_LEN &&
          frame[24u] == NW_WLAN_CATEGORY_VENDOR_SPEC &&
          frame[25u] == NW_AWDL_OUI_0 &&
          frame[26u] == NW_AWDL_OUI_1 &&
          frame[27u] == NW_AWDL_OUI_2) {
        ring->stats.rx_apple_vendor++;
      }
    }
  }

  struct nw_awdl_rx_meta meta;
  enum nw_mgmt_rx_class cls = nw_awdl_classify_rx_frame(frame, len, freq_mhz, rssi_dbm, rx_ts_us, &meta);
  if (cls == NW_MGMT_RX_OTHER) {
    ring->stats.rx_ignored++;
    return cls;
  }
  if (cls == NW_MGMT_RX_MALFORMED) {
    ring->stats.rx_malformed++;
    return cls;
  }

  if (awdl_rx_ring_is_dup(ring, &meta)) {
    ring->stats.rx_dedup_dropped++;
    return cls;
  }

  if (cls == NW_MGMT_RX_AWDL_PSF) ring->stats.rx_psf++;
  else if (cls == NW_MGMT_RX_AWDL_MIF) ring->stats.rx_mif++;
  else ring->stats.rx_action++;

  if (ring->count >= NW_AWDL_RX_RING_SLOTS) {
    ring->stats.rx_dropped_full++;
    return cls;
  }

  struct nw_awdl_rx_slot *slot = &ring->slots[ring->tail];
  slot->meta = meta;
  slot->len = (uint16_t)len;
  memcpy(slot->frame, frame, len);
  ring->tail = (ring->tail + 1u) & (NW_AWDL_RX_RING_SLOTS - 1u);
  ring->count++;
  ring->stats.rx_enqueued++;

  if (ring->callback)
    ring->callback(ring->callback_ctx, &slot->meta, slot->frame, len);
  return cls;
}

int nw_awdl_rx_ring_pop(struct nw_awdl_rx_ring *ring, struct nw_awdl_rx_meta *out_meta,
                        uint8_t *out_buf, size_t out_cap, size_t *out_len) {
  if (!ring || !out_len) return -EINVAL;
  if (ring->count == 0u) return -ENOENT;

  const struct nw_awdl_rx_slot *slot = &ring->slots[ring->head];
  if (out_buf && out_cap < slot->len) {
    *out_len = slot->len;
    return -ENOBUFS;
  }
  if (!out_buf && out_cap > 0u) return -EINVAL;

  if (out_meta) *out_meta = slot->meta;
  if (out_buf) memcpy(out_buf, slot->frame, slot->len);
  *out_len = slot->len;

  ring->head = (ring->head + 1u) & (NW_AWDL_RX_RING_SLOTS - 1u);
  ring->count--;
  ring->stats.rx_popped++;
  return 0;
}

void nw_awdl_rx_hook_bind(struct nw_awdl_rx_ring *ring) {
  __atomic_store_n(&g_active_rx_ring, ring, __ATOMIC_RELEASE);
}

void nw_awdl_rx_hook_unbind(struct nw_awdl_rx_ring *ring) {
  struct nw_awdl_rx_ring *expected = ring;
  if (!ring) {
    __atomic_store_n(&g_active_rx_ring, (struct nw_awdl_rx_ring *)NULL, __ATOMIC_RELEASE);
    return;
  }
  __atomic_compare_exchange_n(&g_active_rx_ring, &expected, (struct nw_awdl_rx_ring *)NULL,
                              false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

int nw_awdl_mgmt_rx_hook(const uint8_t *frame, size_t len, uint32_t freq_mhz,
                         int8_t rssi_dbm, uint64_t rx_ts_us) {
  struct nw_awdl_rx_ring *ring = __atomic_load_n(&g_active_rx_ring, __ATOMIC_ACQUIRE);
  if (!ring || !ring->enabled) return 0;

  enum nw_mgmt_rx_class cls = nw_awdl_rx_ring_ingest(ring, frame, len, freq_mhz, rssi_dbm, rx_ts_us);
  if (cls == NW_MGMT_RX_AWDL_PSF || cls == NW_MGMT_RX_AWDL_MIF ||
      cls == NW_MGMT_RX_AWDL_ACTION)
    return 1;
  /* Swallow malformed Apple AWDL Action frames so mac80211 does not reflect them. */
  if (cls == NW_MGMT_RX_MALFORMED && frame_has_apple_awdl_prefix(frame, len)) return 1;
  return 0;
}
