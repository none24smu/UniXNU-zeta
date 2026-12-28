/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Apple Wireless Direct Link (AWDL) software protocol engine. */
#include "nw_awdl_proto.h"

#include <linux/string.h>

static void put_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_be16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)((v >> 8) & 0xffu);
  p[1] = (uint8_t)(v & 0xffu);
}

static uint16_t get_le16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t get_be16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

uint8_t nw_awdl_freq_to_chan(uint32_t freq_mhz) {
  if (freq_mhz >= 2412u && freq_mhz <= 2472u && ((freq_mhz - 2407u) % 5u) == 0u) {
    return (uint8_t)((freq_mhz - 2407u) / 5u);
  }
  if (freq_mhz == 2484u) {
    return 14u;
  }
  if (freq_mhz >= 5180u && freq_mhz <= 5885u && ((freq_mhz - 5000u) % 5u) == 0u) {
    return (uint8_t)((freq_mhz - 5000u) / 5u);
  }
  return 0u;
}

uint32_t nw_awdl_chan_to_freq(uint8_t chan) {
  if (chan >= 1u && chan <= 13u) {
    return 2407u + (uint32_t)chan * 5u;
  }
  if (chan == 14u) {
    return 2484u;
  }
  if (chan >= 36u && chan <= 177u) {
    return 5000u + (uint32_t)chan * 5u;
  }
  return 0u;
}

uint8_t nw_awdl_freq_to_opclass(uint32_t freq_mhz) {
  if (freq_mhz >= 2412u && freq_mhz <= 2484u) {
    return 81u; /* IEEE 802.11 2.4 GHz 20 MHz */
  }
  if (freq_mhz >= 5180u && freq_mhz <= 5240u) {
    return 115u; /* 5 GHz UNII-1 20 MHz (ch 36..48, incl. ch 44) */
  }
  if (freq_mhz >= 5745u && freq_mhz <= 5825u) {
    return 125u; /* 5 GHz UNII-3 20 MHz (ch 149..165, incl. ch 149) */
  }
  return 0u;
}

uint8_t nw_awdl_freq_to_opclass_bw(uint32_t freq_mhz, uint8_t bw_mhz) {
  if (bw_mhz >= 80u &&
      ((freq_mhz >= 5180u && freq_mhz <= 5240u) ||
       (freq_mhz >= 5745u && freq_mhz <= 5825u))) {
    return NW_AWDL_OPCLASS_5G_80MHZ;
  }
  return nw_awdl_freq_to_opclass(freq_mhz);
}

void nw_awdl_proto_set_vht80(struct nw_awdl_proto *proto, bool enable, bool suppress_ch6) {
  if (!proto) return;
  proto->vht80_enabled = enable;
  proto->suppress_ch6_in_xfer = suppress_ch6;
}

void nw_awdl_mac_to_ipv6_ll(const uint8_t mac[6], uint8_t out_ipv6[16]) {
  if (!mac || !out_ipv6) return;
  memset(out_ipv6, 0, 16u);
  out_ipv6[0] = 0xfeu;
  out_ipv6[1] = 0x80u;
  out_ipv6[8] = (uint8_t)(mac[0] ^ 0x02u);
  out_ipv6[9] = mac[1];
  out_ipv6[10] = mac[2];
  out_ipv6[11] = 0xffu;
  out_ipv6[12] = 0xfeu;
  out_ipv6[13] = mac[3];
  out_ipv6[14] = mac[4];
  out_ipv6[15] = mac[5];
}

static bool is_country_cn(const char cc[2]) {
  return cc[0] == 'C' && cc[1] == 'N';
}

static bool is_country_ch44_primary_only(const char cc[2]) {
  /* Regulatory domains where 5 GHz UNII-3 ch 149 is restricted or SRD-limited
   * and Apple AWDL uses ch 6 + ch 44. */
  static const char kCh44Only[][2] = {
    {'D','E'}, {'F','R'}, {'G','B'}, {'E','U'}, {'J','P'}, {'I','T'},
    {'E','S'}, {'N','L'}, {'S','E'}, {'C','H'}, {'A','T'}, {'B','E'},
    {'I','E'}, {'P','L'}, {'F','I'}, {'D','K'}, {'N','O'}, {'P','T'},
    {'G','R'}, {'C','Z'},
  };
  for (size_t i = 0; i < sizeof(kCh44Only) / sizeof(kCh44Only[0]); ++i) {
    if (cc[0] == kCh44Only[i][0] && cc[1] == kCh44Only[i][1]) return true;
  }
  return false;
}

static bool is_country_us_ca(const char cc[2]) {
  return (cc[0] == 'U' && cc[1] == 'S') || (cc[0] == 'C' && cc[1] == 'A');
}

static uint8_t country_primary_5g_channel(const struct nw_awdl_proto *proto) {
  if (!proto) return 149u;
  if (is_country_cn(proto->country_code)) return 149u;
  if (is_country_ch44_primary_only(proto->country_code)) return 44u;
  if (is_country_us_ca(proto->country_code)) return 44u;
  return 149u;
}

static bool is_country_social_channel(const struct nw_awdl_proto *proto, uint8_t ch) {
  if (ch == 6u) return true;
  if (proto && is_country_cn(proto->country_code)) return ch == 149u;
  if (proto && is_country_ch44_primary_only(proto->country_code)) return ch == 44u;
  return ch == 44u || ch == 149u;
}

static void reset_default_schedules(struct nw_awdl_proto *proto) {
  memset(proto->idle_chanseq, 0, sizeof(proto->idle_chanseq));
  memset(proto->active_chanseq, 0, sizeof(proto->active_chanseq));

  /* Match Apple AWDL slot alignment (verified against macOS 27.3 IO80211AWDLPeer
   * updateNumOfOverlapSlots & live CN/US captures):
   *   slot 8 = 2.4 GHz ch 6 across all regions;
   *   slots 0, 2, 10 (idle) / 0..3, 9..11 (active) = 5 GHz social channels.
   * This guarantees non-zero overlap slots with Apple peers in Low Power and
   * Discovery schedules even before the first peer frame triggers Master sync. */
  if (is_country_cn(proto->country_code)) {
    /* China (CN): idle 4 槽省电（6/149）；active 填满 15 个 5 GHz 槽 + slot 8 = ch 6。 */
    proto->idle_chanseq[0] = 149u;
    proto->idle_chanseq[2] = 149u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 149u;

    for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
      proto->active_chanseq[i] = (i == 8u) ? 6u : 149u;
    }

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_149_MHZ;
  } else if (is_country_ch44_primary_only(proto->country_code)) {
    /* EU / JP: idle ch 6 + ch 44；active 填满 15 个 5 GHz 槽 + slot 8 = ch 6。 */
    proto->idle_chanseq[0] = 44u;
    proto->idle_chanseq[2] = 44u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 44u;

    for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
      proto->active_chanseq[i] = (i == 8u) ? 6u : 44u;
    }

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_44_MHZ;
  } else if (is_country_us_ca(proto->country_code)) {
    /* US / CA: idle ch 44 / 6 / 149；active 填满 slots 0..7=44, slot 8=6, slots 9..15=149。 */
    proto->idle_chanseq[0] = 44u;
    proto->idle_chanseq[2] = 44u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 149u;

    for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
      if (i < 8u) proto->active_chanseq[i] = 44u;
      else if (i == 8u) proto->active_chanseq[i] = 6u;
      else proto->active_chanseq[i] = 149u;
    }

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_44_MHZ;
  } else {
    /* World / unset ("XX"): idle ch 44 / 149 / 6；active 填满 15 个 5 GHz 槽 + slot 8=6。 */
    proto->idle_chanseq[0] = 44u;
    proto->idle_chanseq[2] = 149u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 149u;

    proto->active_chanseq[0] = 44u;
    proto->active_chanseq[1] = 44u;
    for (size_t i = 2u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
      proto->active_chanseq[i] = (i == 8u) ? 6u : 149u;
    }

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_149_MHZ;
  }
}

static void reset_self_election(struct nw_awdl_proto *proto) {
  memset(&proto->election, 0, sizeof(proto->election));
  proto->election.flags = 0u;
  proto->election.id = 0u;
  proto->election.dist_to_master = 0u;
  memcpy(proto->election.master_addr, proto->self_mac, 6u);
  memcpy(proto->election.sync_addr, proto->self_mac, 6u);
  proto->election.master_counter = 0u;
  proto->election.self_counter = 0u;
  proto->election.master_metric = NW_AWDL_DEFAULT_METRIC;
  proto->election.self_metric = NW_AWDL_DEFAULT_METRIC;
}

int nw_awdl_proto_init(struct nw_awdl_proto *proto, const uint8_t self_mac[6], uint64_t now_ms) {
  if (!proto || !self_mac || !nw_p2p_mac_is_valid_unicast(self_mac)) {
    return -1;
  }
  memset(proto, 0, sizeof(*proto));
  memcpy(proto->self_mac, self_mac, 6u);
  nw_awdl_mac_to_ipv6_ll(self_mac, proto->self_ipv6_ll);
  proto->country_code[0] = 'X';
  proto->country_code[1] = 'X';
  memcpy(proto->hostname, "sheng-macos", 12u);
  proto->presence_mode = 4u;
  proto->aw_epoch_us = now_ms * 1000ULL;
  reset_default_schedules(proto);
  reset_self_election(proto);
  return 0;
}

void nw_awdl_proto_set_enabled(struct nw_awdl_proto *proto, bool enabled, uint32_t oper_mode, uint64_t now_ms) {
  if (!proto) return;
  proto->enabled = enabled && (oper_mode != NW_AWDL_OPER_MODE_OFF);
  proto->oper_mode = proto->enabled ? oper_mode : NW_AWDL_OPER_MODE_OFF;
  proto->sync_enabled = proto->enabled;
  if (!proto->enabled) {
    proto->escalate_until_ms = 0u;
    proto->data_burst_win_ms = 0u;
    proto->data_burst_count = 0u;
    proto->current_slot_freq_mhz = 0u;
    proto->has_master_sync = false;
    proto->ahead_win_n = 0u;
    proto->lag_win_n = 0u;
    proto->last_diff_rx_ts_us = 0u;
    proto->last_diff_sync_seq = 0u;
    memset(proto->peers, 0, sizeof(proto->peers));
    proto->peer_count = 0u;
    reset_self_election(proto);
    if (!proto->custom_chanseq) reset_default_schedules(proto);
  } else {
    proto->aw_epoch_us = now_ms * 1000ULL;
    proto->aw_base = 0u;
    proto->has_master_sync = false;
    proto->ahead_win_n = 0u;
    proto->lag_win_n = 0u;
    proto->last_diff_rx_ts_us = 0u;
    proto->last_diff_sync_seq = 0u;
    proto->last_psf_ms = 0u;
    proto->last_mif_ms = 0u;
  }
}

void nw_awdl_proto_set_country(struct nw_awdl_proto *proto, const char cc[2]) {
  if (!proto || !cc) return;
  if (cc[0] >= 'A' && cc[0] <= 'Z' && cc[1] >= 'A' && cc[1] <= 'Z') {
    bool changed = (proto->country_code[0] != cc[0] || proto->country_code[1] != cc[1]);
    proto->country_code[0] = cc[0];
    proto->country_code[1] = cc[1];
    if (changed && !proto->custom_chanseq) {
      reset_default_schedules(proto);
    }
  }
}

uint8_t nw_awdl_proto_master_channel(const struct nw_awdl_proto *proto) {
  if (!proto) return 149u;
  uint8_t ch = nw_awdl_freq_to_chan(proto->preferred_5g_freq_mhz);
  if (ch != 0u) return ch;
  return is_country_cn(proto->country_code) ? 149u : 44u;
}

uint8_t nw_awdl_proto_secondary_channel(const struct nw_awdl_proto *proto) {
  if (!proto) return 6u;
  if (is_country_cn(proto->country_code) || is_country_ch44_primary_only(proto->country_code)) {
    return 6u;
  }
  uint8_t master = nw_awdl_proto_master_channel(proto);
  return (master == 149u) ? 44u : 149u;
}

int nw_awdl_proto_set_chanseq_mhz(struct nw_awdl_proto *proto, const uint16_t *freqs_mhz, size_t count) {
  if (!proto || !freqs_mhz || count == 0u || count > NW_AWDL_CHANSEQ_LEN) {
    return -1;
  }
  uint8_t next[NW_AWDL_CHANSEQ_LEN];
  memset(next, 0, sizeof(next));
  size_t non_zero = 0u;
  bool has_ch6 = false;
  uint16_t last_5g = 0u;
  for (size_t i = 0; i < count; ++i) {
    if (freqs_mhz[i] == 0u) {
      next[i] = 0u;
      continue;
    }
    if (!nw_awdl_is_supported_channel(freqs_mhz[i])) {
      return -1;
    }
    next[i] = nw_awdl_freq_to_chan(freqs_mhz[i]);
    non_zero++;
    if (next[i] == 6u) has_ch6 = true;
    if (freqs_mhz[i] >= 5180u) {
      last_5g = freqs_mhz[i];
      proto->preferred_5g_freq_mhz = freqs_mhz[i];
    }
  }
  /* IO80211AWDLPeer::updateAwdlChanSeq rejects a peer sequence whose first channel is 0 (reason=1), so slot 0 never
   * stays empty: use the 5 GHz social channel of this sequence, or its first channel when it has none. */
  if (next[0] == 0u && non_zero > 0u) {
    if (last_5g != 0u) {
      next[0] = nw_awdl_freq_to_chan(last_5g);
    } else {
      for (size_t i = 1; i < count; ++i) {
        if (next[i] != 0u) {
          next[0] = next[i];
          break;
        }
      }
    }
    non_zero++;
  }
  memcpy(proto->idle_chanseq, next, sizeof(next));
  if (non_zero > 4u) {
    memcpy(proto->active_chanseq, next, sizeof(next));
  } else if (last_5g != 0u) {
    uint8_t ch5 = nw_awdl_freq_to_chan(last_5g);
    memcpy(proto->active_chanseq, next, sizeof(next));
    for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
      if (i == 8u) {
        if (proto->active_chanseq[i] == 0u)
          proto->active_chanseq[i] = has_ch6 ? 6u : ch5;
      } else if (proto->active_chanseq[i] == 0u) {
        proto->active_chanseq[i] = ch5;
      }
    }
  }
  memcpy(proto->configured_idle_chanseq, proto->idle_chanseq, sizeof(proto->configured_idle_chanseq));
  memcpy(proto->configured_active_chanseq, proto->active_chanseq, sizeof(proto->configured_active_chanseq));
  proto->configured_5g_freq_mhz = proto->preferred_5g_freq_mhz;
  proto->custom_chanseq = true;
  return 0;
}

int nw_awdl_proto_set_service_tlvs(struct nw_awdl_proto *proto, const uint8_t *tlvs, size_t len) {
  if (!proto) return -1;
  if (len > NW_AWDL_MAX_SERVICE_TLVS) return -1;
  if (len > 0u) {
    if (!tlvs || nw_awdl_validate_tlvs(tlvs, len, NULL) != 0) return -1;
  }
  /* The board passes the ARPA TLV (0x10: flags, one host label, 0xc00c) along with the services: it supplies the
   * host name for the MIF's own ARPA TLV and is not sent again as a service. A malformed one is dropped.
   * First pass: host name, and whether the remaining TLVs differ from what is stored; second pass copies them. */
  size_t kept_len = 0u;
  bool changed = false;
  for (size_t off = 0u; off + NW_AWDL_TLV_HDR_LEN <= len;) {
    uint16_t vl = (uint16_t)(tlvs[off + 1u] | (tlvs[off + 2u] << 8));
    size_t rec = NW_AWDL_TLV_HDR_LEN + (size_t)vl;
    if (tlvs[off] == NW_AWDL_TLV_ARPA) {
      const uint8_t *v = tlvs + off + NW_AWDL_TLV_HDR_LEN;
      size_t hl = vl >= 2u ? v[1] : 0u;
      if (vl >= 5u && hl >= 1u && hl < sizeof(proto->hostname) && vl == 4u + hl && v[2u + hl] == 0xc0u &&
          v[3u + hl] == 0x0cu) {
        memcpy(proto->hostname, v + 2u, hl);
        proto->hostname[hl] = '\0';
      }
    } else {
      if (!changed && (kept_len + rec > proto->service_tlv_len ||
                       memcmp(proto->service_tlvs + kept_len, tlvs + off, rec) != 0)) {
        changed = true;
      }
      kept_len += rec;
    }
    off += rec;
  }
  if (kept_len != proto->service_tlv_len) changed = true;
  if (changed) {
    size_t w = 0u;
    for (size_t off = 0u; off + NW_AWDL_TLV_HDR_LEN <= len;) {
      size_t rec = NW_AWDL_TLV_HDR_LEN + (size_t)(uint16_t)(tlvs[off + 1u] | (tlvs[off + 2u] << 8));
      if (tlvs[off] != NW_AWDL_TLV_ARPA) {
        memmove(proto->service_tlvs + w, tlvs + off, rec);
        w += rec;
      }
      off += rec;
    }
  }
  len = kept_len;
  proto->service_tlv_len = (uint16_t)len;
  if (changed || len == 0u) {
    proto->service_tlv_cursor = 0u;
    if (changed) proto->service_sui++;
  }
  return 0;
}

int nw_awdl_build_service_params_tlv(uint16_t sui, uint32_t values_bitmap,
                                     const uint8_t *values, uint8_t *out,
                                     size_t out_cap, size_t *out_len) {
  if (!out || !out_len) return -1;
  if (values_bitmap != 0u && !values) return -1;

  uint16_t val_count = 0u;
  for (unsigned i = 0u; i < 32u; ++i) {
    if ((values_bitmap >> i) & 1u) val_count++;
  }
  uint16_t tlv_val_len = (uint16_t)(NW_AWDL_SERVICE_PARAMS_MIN_VAL_LEN + val_count);
  size_t total = NW_AWDL_TLV_HDR_LEN + (size_t)tlv_val_len;
  if (total > out_cap) return -1;

  out[0] = NW_AWDL_TLV_SERVICE_PARAMS;
  put_le16(out + 1u, tlv_val_len);
  out[3] = 0u;
  out[4] = 0u;
  out[5] = 0u;
  put_le16(out + 6u, sui);
  put_le32(out + 8u, values_bitmap);

  size_t off = 12u;
  for (unsigned i = 0u; i < 32u; ++i) {
    if ((values_bitmap >> i) & 1u) {
      out[off++] = values[i];
    }
  }
  *out_len = total;
  return 0;
}

int nw_awdl_election_compare(const struct nw_awdl_election_state *a, const struct nw_awdl_election_state *b) {
  if (!a || !b) return 0;
  if (a->master_metric != b->master_metric) {
    return (a->master_metric > b->master_metric) ? 1 : -1;
  }
  if (a->master_counter != b->master_counter) {
    return (a->master_counter > b->master_counter) ? 1 : -1;
  }
  int cmp = memcmp(a->master_addr, b->master_addr, 6u);
  if (cmp != 0) {
    return (cmp > 0) ? 1 : -1;
  }
  return 0;
}

bool nw_awdl_proto_is_master(const struct nw_awdl_proto *proto) {
  if (!proto) return false;
  return memcmp(proto->election.master_addr, proto->self_mac, 6u) == 0;
}

bool nw_awdl_proto_is_escalated(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return false;
  if (proto->escalate_until_ms > now_ms) return true;
  for (size_t i = 0; i < NW_AWDL_MAX_PEERS; ++i) {
    if (proto->peers[i].in_use && proto->peers[i].escalate_until_ms > now_ms) {
      return true;
    }
  }
  return false;
}

static uint8_t effective_slot_chan(const struct nw_awdl_proto *proto, uint8_t idx, uint64_t now_ms) {
  idx = (uint8_t)(idx % NW_AWDL_CHANSEQ_LEN);
  /* HWDP 锁驻 5 GHz（hwdp_5g_lock）时射频 16 槽都在 5 GHz：空闲态也走下方 suppress 分支如实通告，
   * 否则对端只在稀疏 idle 槽（CN 实测仅 slot 2/10）给我们发帧，握手重传、接收只有 ~4 MiB/s。 */
  if (!nw_awdl_proto_is_escalated(proto, now_ms) &&
      !(proto->hwdp_5g_lock && proto->suppress_ch6_in_xfer)) {
    return proto->idle_chanseq[idx];
  }
  /* 优先定位处于单播传输升级期的活跃对端，供 slot 8 抑制与数据槽跟随共用。 */
  const struct nw_awdl_peer *best_xfer = NULL;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    const struct nw_awdl_peer *p = &proto->peers[i];
    if (!p->in_use || !p->has_chanseq || p->escalate_until_ms <= now_ms) continue;
    if (!best_xfer || p->last_seen_ms > best_xfer->last_seen_ms) {
      best_xfer = p;
    }
  }
  /* 硬件 VHT80 数据面激活期间（suppress_ch6_in_xfer）：
   * - 空闲/发现/握手期（xfer_lock_until_ms <= now_ms）：全部 16 槽锁驻本国 5 GHz 主社交信道
   *   （CN/US ch149=5745 MHz），0 次切频，确保 Finder 秒出设备与稳定握手；
   * - 批量传输锁定期（xfer_lock_until_ms > now_ms）：全部 16 槽统一锁驻活跃对端出现频次最高的
   *   5 GHz 非 DFS 数据信道（例如关联在 ch157=5785 MHz 的对端），全程仅切频 1 次并在传输结束
   *   2.5s 后切回 5745，既消除每 64ms 切频停顿，又与对端 82%–100% 同频跑满 VHT80 速率。 */
  if (proto->suppress_ch6_in_xfer) {
    if (proto->xfer_lock_until_ms > now_ms && best_xfer) {
      uint8_t best_ch = 0u;
      uint8_t best_cnt = 0u;
      for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
        uint8_t ch = best_xfer->chanseq[i];
        uint32_t f = ch ? nw_awdl_chan_to_freq(ch) : 0u;
        if (f < 5180u || !nw_awdl_is_supported_channel(f)) continue;
        uint8_t cnt = 0u;
        for (size_t j = 0u; j < NW_AWDL_CHANSEQ_LEN; ++j) {
          if (best_xfer->chanseq[j] == ch) cnt++;
        }
        if (cnt > best_cnt) {
          best_cnt = cnt;
          best_ch = ch;
        }
      }
      if (best_ch != 0u) return best_ch;
    }
    uint8_t mch = nw_awdl_proto_master_channel(proto);
    if (mch != 0u) return mch;
  }
  /* 社交锚点槽（0, 2, 8, 10）始终坚守本国社交信道以维持多对端发现与 Master 同步。 */
  if (idx == 0u || idx == 2u || idx == 8u || idx == 10u) {
    if (proto->active_chanseq[idx] != 0u) return proto->active_chanseq[idx];
  }
  /* 其余 12 个数据扩展槽：若当前有处于单播传输升级期的对端且其在 idx 槽驻留受支持的 5 GHz 非 DFS 信道，
   * 动态跟随对端信道，消除异频关联对端导致的 75% 槽位失联与盲区。 */
  if (best_xfer) {
    uint8_t pch = best_xfer->chanseq[idx];
    uint32_t pfreq = pch ? nw_awdl_chan_to_freq(pch) : 0u;
    if (pfreq >= 5180u && nw_awdl_is_supported_channel(pfreq)) {
      return pch;
    }
  }
  return proto->active_chanseq[idx];
}

uint32_t nw_awdl_proto_slot_freq_mhz(const struct nw_awdl_proto *proto, uint8_t slot, uint64_t now_ms) {
  if (!proto || !proto->enabled) return 0u;
  uint8_t ch = effective_slot_chan(proto, slot, now_ms);
  return ch ? nw_awdl_chan_to_freq(ch) : 0u;
}

/* AW number at host time now_us: aw_base counts from aw_epoch_us in 16 TU steps (wraps like the 16-bit field). */
uint64_t nw_awdl_proto_aw_index(const struct nw_awdl_proto *proto, uint64_t now_us) {
  if (!proto) return 0u;
  uint64_t delta_us = (now_us >= proto->aw_epoch_us) ? (now_us - proto->aw_epoch_us) : 0ULL;
  return (uint64_t)proto->aw_base + delta_us / NW_AWDL_AW_US;
}

uint8_t nw_awdl_proto_slot_at(const struct nw_awdl_proto *proto, uint64_t now_us) {
  return (uint8_t)((nw_awdl_proto_aw_index(proto, now_us) / NW_AWDL_SLOT_AWS) % NW_AWDL_CHANSEQ_LEN);
}

uint32_t nw_awdl_proto_current_freq_mhz(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return 0u;
  return nw_awdl_proto_slot_freq_mhz(proto, nw_awdl_proto_slot_at(proto, now_ms * 1000ULL), now_ms);
}

/* Time left on the current slot's channel: the rest of this 64 TU slot, bounded to [20, 66] ms. Following
 * slots on the same channel get their own ROC after the STA gap, so en0 keeps its share of the radio. */
uint32_t nw_awdl_proto_consecutive_slot_dwell_ms(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return 0u;
  uint64_t now_us = now_ms * 1000ULL;
  uint64_t aw = nw_awdl_proto_aw_index(proto, now_us);
  uint8_t slot = (uint8_t)((aw / NW_AWDL_SLOT_AWS) % NW_AWDL_CHANSEQ_LEN);
  uint8_t ch = effective_slot_chan(proto, slot, now_ms);
  if (ch == 0u) return 0u;
  uint64_t delta_us = (now_us >= proto->aw_epoch_us) ? (now_us - proto->aw_epoch_us) : 0ULL;
  uint64_t into_aw_us = delta_us % NW_AWDL_AW_US;
  uint64_t left_us = (uint64_t)(NW_AWDL_SLOT_AWS - (aw % NW_AWDL_SLOT_AWS)) * NW_AWDL_AW_US - into_aw_us;
  uint64_t dwell = (left_us + 999u) / 1000ULL;
  if (dwell < 20u) dwell = 20u;
  if (dwell > NW_AWDL_SLOT_US / 1000u + 1u) dwell = NW_AWDL_SLOT_US / 1000u + 1u;
  return (uint32_t)dwell;
}

uint32_t nw_awdl_proto_multi_slot_dwell_ms(const struct nw_awdl_proto *proto, uint64_t now_ms, uint8_t max_slots) {
  if (!proto || !proto->enabled) return 0u;
  if (max_slots < 1u) max_slots = 1u;
  if (max_slots > 8u) max_slots = 8u;
  uint64_t now_us = now_ms * 1000ULL;
  uint64_t aw = nw_awdl_proto_aw_index(proto, now_us);
  uint8_t cur_slot = (uint8_t)((aw / NW_AWDL_SLOT_AWS) % NW_AWDL_CHANSEQ_LEN);
  uint32_t f0 = nw_awdl_proto_slot_freq_mhz(proto, cur_slot, now_ms);
  if (f0 == 0u) return 0u;
  uint64_t delta_us = (now_us >= proto->aw_epoch_us) ? (now_us - proto->aw_epoch_us) : 0ULL;
  uint64_t into_aw_us = delta_us % NW_AWDL_AW_US;
  uint64_t left_us = (uint64_t)(NW_AWDL_SLOT_AWS - (aw % NW_AWDL_SLOT_AWS)) * NW_AWDL_AW_US - into_aw_us;
  for (uint8_t k = 1u; k < max_slots; ++k) {
    uint8_t nslot = (uint8_t)((cur_slot + k) % NW_AWDL_CHANSEQ_LEN);
    if (nw_awdl_proto_slot_freq_mhz(proto, nslot, now_ms) != f0) break;
    left_us += NW_AWDL_SLOT_US;
  }
  uint64_t dwell = (left_us + 999u) / 1000ULL;
  if (dwell < 20u) dwell = 20u;
  if (dwell > 540u) dwell = 540u;
  return (uint32_t)dwell;
}

uint32_t nw_awdl_proto_slot_offset_us(const struct nw_awdl_proto *proto, uint64_t now_us) {
  if (!proto) return 0u;
  uint64_t delta_us = (now_us >= proto->aw_epoch_us) ? (now_us - proto->aw_epoch_us) : 0ULL;
  uint64_t aw = (uint64_t)proto->aw_base + delta_us / NW_AWDL_AW_US;
  return (uint32_t)((aw % NW_AWDL_SLOT_AWS) * NW_AWDL_AW_US + delta_us % NW_AWDL_AW_US);
}

uint32_t nw_awdl_proto_slot_remaining_ms(const struct nw_awdl_proto *proto, uint64_t now_us) {
  if (!proto || !proto->enabled) return 0u;
  uint32_t off_us = nw_awdl_proto_slot_offset_us(proto, now_us);
  if (off_us >= NW_AWDL_SLOT_US) return 0u;
  return (uint32_t)((NW_AWDL_SLOT_US - off_us + 500u) / 1000u);
}

uint8_t nw_awdl_proto_peer_chan_at(const struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_us) {
  if (!proto || !mac) return 0u;
  for (size_t i = 0; i < NW_AWDL_MAX_PEERS; ++i) {
    const struct nw_awdl_peer *p = &proto->peers[i];
    if (!p->in_use || !p->has_chanseq || memcmp(p->mac, mac, 6u) != 0) continue;
    return p->chanseq[nw_awdl_proto_slot_at(proto, now_us)];
  }
  return 0u;
}

bool nw_awdl_proto_peer_ready_on_chan_ex(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                         uint32_t freq_mhz, uint64_t now_us, bool strict_next_8ms) {
  if (!proto || !da || (da[0] & 0x01u) != 0u) return true;
  uint8_t ch = nw_awdl_freq_to_chan(freq_mhz);
  if (ch == 0u) return false;
  const struct nw_awdl_peer *peer = NULL;
  for (size_t i = 0; i < NW_AWDL_MAX_PEERS; ++i) {
    if (proto->peers[i].in_use && memcmp(proto->peers[i].mac, da, 6u) == 0) {
      peer = &proto->peers[i];
      break;
    }
  }
  if (!peer || !peer->has_chanseq) return true;
  bool has_common = false;
  uint64_t now_ms = now_us / 1000ULL;
  for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    uint8_t pch = peer->chanseq[i];
    if (pch != 0u && (pch == effective_slot_chan(proto, (uint8_t)i, now_ms) || pch == proto->idle_chanseq[i])) {
      has_common = true;
      break;
    }
  }
  if (!has_common) return true;
  uint8_t s_now = nw_awdl_proto_slot_at(proto, now_us);
  if (peer->chanseq[s_now] != ch) return false;
  if (!strict_next_8ms) return true;
  uint8_t s_end = nw_awdl_proto_slot_at(proto, now_us + 8000ULL);
  return peer->chanseq[s_end] == ch;
}

bool nw_awdl_proto_peer_ready_on_chan(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                      uint32_t freq_mhz, uint64_t now_us) {
  return nw_awdl_proto_peer_ready_on_chan_ex(proto, da, freq_mhz, now_us, true);
}

/* Which of our slots (current one +-2) the sender's own sequence puts on the channel this frame arrived on. */
static void note_rx_alignment(struct nw_awdl_proto *proto, const struct nw_awdl_peer *peer,
                              const struct nw_awdl_rx_meta *meta) {
  if (!peer->has_chanseq || meta->rx_ts_us == 0u) return;
  uint8_t ch = nw_awdl_freq_to_chan(meta->freq_mhz);
  if (ch == 0u) return;
  uint8_t s = nw_awdl_proto_slot_at(proto, meta->rx_ts_us);
  for (int k = -2; k <= 2; ++k) {
    uint8_t idx = (uint8_t)(((int)s + (int)NW_AWDL_CHANSEQ_LEN + k) % (int)NW_AWDL_CHANSEQ_LEN);
    if (peer->chanseq[idx] == ch) proto->stats.rx_align[k + 2]++;
  }
  proto->stats.rx_align_n++;
  uint32_t q = nw_awdl_proto_slot_offset_us(proto, meta->rx_ts_us) / NW_AWDL_AW_US;
  if (q < 4u) proto->stats.rx_slotq[q]++;
}

bool nw_awdl_proto_ch6_active(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return false;
  if (proto->current_slot_freq_mhz == NW_AWDL_SOCIAL_CH_6_MHZ) return true;
  const uint8_t *seq = nw_awdl_proto_is_escalated(proto, now_ms) ? proto->active_chanseq : proto->idle_chanseq;
  for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    if (seq[i] == 6u) return true;
  }
  return false;
}

static struct nw_awdl_peer *find_peer(struct nw_awdl_proto *proto, const uint8_t mac[6]) {
  for (size_t i = 0; i < NW_AWDL_MAX_PEERS; ++i) {
    if (proto->peers[i].in_use && memcmp(proto->peers[i].mac, mac, 6u) == 0) {
      return &proto->peers[i];
    }
  }
  return NULL;
}

static bool note_eth_escalation(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len,
                                uint64_t now_ms, bool allow_small_burst) {
  if (!proto || !proto->enabled || !eth || len < 14u + 40u) {
    return false;
  }
  uint16_t etype = get_be16(eth + 12u);
  if (etype != 0x86ddu) {
    return false;
  }
  const uint8_t *ip6 = eth + 14u;
  if ((ip6[0] >> 4) != 6u) {
    return false;
  }
  uint16_t ip6_plen = get_be16(ip6 + 4u);
  uint8_t next_hdr = ip6[6];
  size_t l4_off = 14u + 40u;
  bool escalate = false;
  bool small_data = false;

  if (next_hdr == 6u && len >= l4_off + 20u) {
    /* IPv6 TCP: immediate escalate on SYN, port 8770, or large (> 512 B) TCP payload.
     * Small TCP payloads escalate only on TX burst (>= 3 pkts/250 ms) so background
     * keepalives do not pin AWDL off-channel; 0-payload ACKs/FINs/RSTs never escalate. */
    const uint8_t *tcp = eth + l4_off;
    uint16_t sport = get_be16(tcp + 0u);
    uint16_t dport = get_be16(tcp + 2u);
    uint8_t tcp_flags = tcp[13];
    size_t tcp_hlen = (size_t)((tcp[12] >> 4) & 0x0fu) * 4u;
    if ((tcp_flags & 0x02u) != 0u || sport == 8770u || dport == 8770u) {
      escalate = true;
    } else if (tcp_hlen >= 20u && len > l4_off + tcp_hlen && (ip6_plen == 0u || ip6_plen > tcp_hlen)) {
      if (len > NW_AWDL_ESCALATION_LARGE_LEN) {
        escalate = true;
      } else {
        small_data = true;
      }
    }
  } else if (next_hdr == 17u && len >= l4_off + 8u) {
    /* IPv6 UDP: immediate escalate on mDNS (5353), QUIC Initial (0xC0..0xCF), or
     * large (> 512 B) unicast UDP payload; small unicast UDP requires a TX burst. */
    const uint8_t *udp = eth + l4_off;
    uint16_t sport = get_be16(udp + 0u);
    uint16_t dport = get_be16(udp + 2u);
    if (sport == 5353u || dport == 5353u) {
      escalate = true;
    } else if (len >= l4_off + 8u + 5u && ((udp[8] & 0xf0u) == 0xc0u)) {
      escalate = true;
    } else if ((eth[0] & 0x01u) == 0u && len > l4_off + 8u && (ip6_plen == 0u || ip6_plen > 8u)) {
      if (len > NW_AWDL_ESCALATION_LARGE_LEN) {
        escalate = true;
      } else {
        small_data = true;
      }
    }
  } else if (next_hdr == 58u && len >= l4_off + 4u) {
    /* IPv6 ICMPv6 Neighbor Solicitation (135) / Advertisement (136) for AWDL link-local peers. */
    uint8_t icmp_type = eth[l4_off];
    if (icmp_type == 135u || icmp_type == 136u) {
      escalate = true;
    }
  }

  if (!escalate && small_data && allow_small_burst) {
    if (proto->data_burst_win_ms == 0u || now_ms < proto->data_burst_win_ms ||
        (now_ms - proto->data_burst_win_ms) > NW_AWDL_ESCALATION_BURST_WIN_MS) {
      proto->data_burst_win_ms = now_ms;
      proto->data_burst_count = 1u;
    } else if (proto->data_burst_count < 255u) {
      proto->data_burst_count++;
    }
    if (proto->data_burst_count >= NW_AWDL_ESCALATION_BURST_PKTS) {
      escalate = true;
    }
  }

  if (escalate) {
    uint64_t until = now_ms + NW_AWDL_ESCALATION_HOLD_MS;
    if (until > proto->escalate_until_ms) {
      proto->escalate_until_ms = until;
    }
    struct nw_awdl_peer *peer = find_peer(proto, eth);
    if (!peer) peer = find_peer(proto, eth + 6u);
    if (peer) {
      peer->escalate_until_ms = until;
    }
    proto->stats.escalations++;
  }
  return escalate;
}

bool nw_awdl_proto_note_tx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms) {
  return note_eth_escalation(proto, eth, len, now_ms, true);
}

bool nw_awdl_proto_note_rx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms) {
  if (proto && proto->enabled && eth && len >= 14u) {
    nw_awdl_proto_touch_peer(proto, eth + 6u, now_ms);
  }
  return note_eth_escalation(proto, eth, len, now_ms, false);
}

void nw_awdl_proto_touch_peer(struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_ms) {
  if (!proto || !proto->enabled || !mac) return;
  struct nw_awdl_peer *peer = find_peer(proto, mac);
  if (peer && now_ms > peer->last_seen_ms) {
    peer->last_seen_ms = now_ms;
  }
}

static struct nw_awdl_peer *find_or_alloc_peer(struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_ms) {
  struct nw_awdl_peer *existing = find_peer(proto, mac);
  if (existing) return existing;

  struct nw_awdl_peer *victim = NULL;
  for (size_t i = 0; i < NW_AWDL_MAX_PEERS; ++i) {
    if (!proto->peers[i].in_use) {
      victim = &proto->peers[i];
      break;
    }
  }
  if (!victim) {
    /* Evict oldest peer if full. */
    victim = &proto->peers[0];
    for (size_t i = 1; i < NW_AWDL_MAX_PEERS; ++i) {
      if (proto->peers[i].last_seen_ms < victim->last_seen_ms) {
        victim = &proto->peers[i];
      }
    }
    if (proto->peer_count > 0u) proto->peer_count--;
  }

  memset(victim, 0, sizeof(*victim));
  victim->in_use = true;
  memcpy(victim->mac, mac, 6u);
  nw_awdl_mac_to_ipv6_ll(mac, victim->ipv6_ll);
  victim->last_seen_ms = now_ms;
  proto->peer_count++;
  proto->stats.peers_added++;
  return victim;
}

static void parse_chanseq_body(struct nw_awdl_peer *peer, const uint8_t *v, size_t l) {
  /* Header: count-1(1), encoding(1), duplicate(1), step(1), fill(2) + entries */
  if (l < 6u) return;
  uint8_t total_cnt = (uint8_t)(v[0] + 1u);
  uint8_t cnt = total_cnt > NW_AWDL_CHANSEQ_LEN ? NW_AWDL_CHANSEQ_LEN : total_cnt;
  uint8_t enc = v[1];
  if (enc == NW_AWDL_CHANSEQ_ENC_SIMPLE && l >= (size_t)(6u + cnt)) {
    memset(peer->chanseq, 0, sizeof(peer->chanseq));
    memcpy(peer->chanseq, v + 6u, cnt);
    peer->has_chanseq = true;
  } else if ((enc == NW_AWDL_CHANSEQ_ENC_LEGACY || enc == NW_AWDL_CHANSEQ_ENC_OPCLASS) &&
             l >= (size_t)(6u + cnt * 2u)) {
    /* 2-byte entries: {chan, opclass} (enc=3) or {chan, flags} (enc=1) */
    memset(peer->chanseq, 0, sizeof(peer->chanseq));
    for (uint8_t i = 0; i < cnt; ++i) {
      peer->chanseq[i] = v[6u + (size_t)i * 2u];
    }
    peer->has_chanseq = true;
  }
}

static bool parse_peer_tlvs(struct nw_awdl_peer *peer, const uint8_t *tlvs, size_t len) {
  size_t pos = 0u;
  bool got_v2_election = false;
  bool got_chanseq_tlv = false;
  bool got_sync = false;
  while (pos + NW_AWDL_TLV_HDR_LEN <= len) {
    uint8_t t = tlvs[pos];
    uint16_t l = get_le16(tlvs + pos + 1u);
    pos += NW_AWDL_TLV_HDR_LEN;
    if (l > len - pos) break;
    const uint8_t *v = tlvs + pos;

    switch (t) {
      case NW_AWDL_TLV_CHANSEQ: {
        parse_chanseq_body(peer, v, l);
        got_chanseq_tlv = true;
        break;
      }
      case NW_AWDL_TLV_SYNCPARAMS: {
        /* 26C5035r parseAwdlSyncParamsTlv offsets: master_addr at +21, aw_seq at +29,
         * embedded ChanSeq at +33 (min total value len 39 B). */
        if (l >= 33u) {
          peer->aw_seq = get_le16(v + 29u);
          peer->tx_down_tu = get_le16(v + 1u);
          peer->has_sync = true;
          got_sync = true;
          peer->last_next_ch = v[0];
          if (!peer->has_election) {
            memcpy(peer->election.master_addr, v + 21u, 6u);
          }
        }
        if (l >= 39u && !got_chanseq_tlv) {
          parse_chanseq_body(peer, v + 33u, l - 33u);
        }
        break;
      }
      case NW_AWDL_TLV_ELECTION: {
        /* Election v1 (21 B): flags(1), id(2), dist(1), unknown(1), master(6), master_metric(4),
         * self_metric(4), unknown(2) (OWL / Wireshark layout). It carries no master counter. */
        if (l >= 19u && !got_v2_election) {
          peer->election.flags = v[0];
          peer->election.id = get_le16(v + 1u);
          peer->election.dist_to_master = v[3];
          memcpy(peer->election.master_addr, v + 5u, 6u);
          memcpy(peer->election.sync_addr, peer->mac, 6u);
          peer->election.master_metric = get_le32(v + 11u);
          peer->election.self_metric = get_le32(v + 15u);
          peer->has_election = true;
        }
        break;
      }
      case NW_AWDL_TLV_ELECTION_V2: {
        /* Election v2 (40 bytes): master_addr(6), sync_addr(6), master_counter(4),
         * dist_to_master(4), master_metric(4), self_metric(4), unknown(4), reserved(4),
         * self_counter(4) (Wireshark's AWDL layout). */
        if (l >= 32u) {
          memcpy(peer->election.master_addr, v + 0u, 6u);
          memcpy(peer->election.sync_addr, v + 6u, 6u);
          peer->election.master_counter = get_le32(v + 12u);
          peer->election.dist_to_master = (uint16_t)get_le32(v + 16u);
          peer->election.master_metric = get_le32(v + 20u);
          peer->election.self_metric = get_le32(v + 24u);
          peer->election.self_counter = l >= 40u ? get_le32(v + 36u) : get_le32(v + 28u);
          peer->has_election = true;
          got_v2_election = true;
        }
        break;
      }
      case NW_AWDL_TLV_SERVICE_PARAMS: {
        if (l >= NW_AWDL_SERVICE_PARAMS_MIN_VAL_LEN && l <= NW_AWDL_SERVICE_PARAMS_MAX_VAL_LEN) {
          peer->service_sui = get_le16(v + 3u);
          peer->service_bitmap = get_le32(v + 5u);
          peer->has_service_params = true;
        }
        break;
      }
      case NW_AWDL_TLV_DATA_PATH_STATE: {
        /* 26C5035r parseAwdlDataPathTLVAndTakeAction mandatory 7 B prefix:
         * flags(2), country_code(3), social_channel_map(2). */
        if (l >= 7u) {
          if (v[2] >= 'A' && v[2] <= 'Z' && v[3] >= 'A' && v[3] <= 'Z') {
            peer->country_code[0] = (char)v[2];
            peer->country_code[1] = (char)v[3];
          }
          peer->social_channel_map = get_le16(v + 5u);
        }
        break;
      }
      case NW_AWDL_TLV_VERSION: {
        if (l >= 2u) {
          peer->version = v[0];
          peer->devclass = v[1];
        }
        break;
      }
      case NW_AWDL_TLV_ENH_DATA_RATE_CAPS: {
        if (l >= 8u) {
          size_t cp = l < sizeof(peer->ht_caps) ? l : sizeof(peer->ht_caps);
          memcpy(peer->ht_caps, v, cp);
          peer->has_ht_caps = true;
          if (peer->max_nss < 1u) peer->max_nss = 1u;
          if (l >= 7u && v[6] != 0u && peer->max_nss < 2u) peer->max_nss = 2u;
          if (peer->chan_width_mhz < 40u) {
            peer->chan_width_mhz = (get_le16(v + 2u) & 0x0002u) ? 40u : 20u;
          }
        }
        break;
      }
      case NW_AWDL_TLV_IEEE80211_CNTNR: {
        size_t off = 0u;
        while (off + 2u <= l) {
          uint8_t eid = v[off];
          uint8_t elen = v[off + 1u];
          if (eid == 191u && elen == 12u && off + 14u <= l) {
            memcpy(peer->vht_caps, v + off, 14u);
            peer->has_vht_caps = true;
            peer->chan_width_mhz = 80u;
            uint16_t rx_mcs = get_le16(v + off + 6u);
            uint8_t nss = 1u;
            for (uint8_t s = 0u; s < 4u; ++s) {
              if (((rx_mcs >> (s * 2u)) & 0x3u) != 0x3u) nss = (uint8_t)(s + 1u);
            }
            if (nss > peer->max_nss) peer->max_nss = nss;
            break;
          }
          if (off + 2u + (size_t)elen <= l && eid != 0u) {
            off += 2u + (size_t)elen;
          } else {
            off++;
          }
        }
        break;
      }
      case NW_AWDL_TLV_SERVICE_REQUEST:
      case NW_AWDL_TLV_SERVICE_RESPONSE:
      default:
        break;
    }
    pos += l;
  }
  return got_sync;
}

void nw_awdl_proto_recompute_election(struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto) return;
  (void)now_ms;

  struct nw_awdl_election_state best;
  memset(&best, 0, sizeof(best));
  best.dist_to_master = 0u;
  memcpy(best.master_addr, proto->self_mac, 6u);
  memcpy(best.sync_addr, proto->self_mac, 6u);
  best.master_counter = proto->election.self_counter;
  best.self_counter = proto->election.self_counter;
  best.master_metric = proto->election.self_metric;
  best.self_metric = proto->election.self_metric;

  const struct nw_awdl_peer *best_peer = NULL;
  for (size_t i = 0; i < NW_AWDL_MAX_PEERS; ++i) {
    const struct nw_awdl_peer *p = &proto->peers[i];
    if (!p->in_use || !p->has_election) continue;
    if (p->rssi_dbm < NW_AWDL_SYNC_MIN_RSSI_DBM) continue;
    if (!nw_p2p_mac_is_valid_unicast(p->election.master_addr)) continue;

    struct nw_awdl_election_state cand = p->election;
    cand.dist_to_master = (uint16_t)(p->election.dist_to_master + 1u);
    memcpy(cand.sync_addr, p->mac, 6u);
    cand.self_counter = proto->election.self_counter;
    cand.self_metric = proto->election.self_metric;

    int cmp = nw_awdl_election_compare(&cand, &best);
    if (cmp > 0 || (cmp == 0 && cand.dist_to_master < best.dist_to_master)) {
      best = cand;
      best_peer = p;
    }
  }

  bool master_changed = memcmp(proto->election.master_addr, best.master_addr, 6u) != 0;
  bool parent_changed = master_changed ||
                        memcmp(proto->election.sync_addr, best.sync_addr, 6u) != 0;
  if (parent_changed) {
    proto->stats.elections_changed++;
  }
  if (master_changed) {
    proto->has_master_sync = false;
  }
  proto->election = best;

  if (best_peer) {
    /* Follow the sync parent's AW timing: its frame was meant for target_tx (sender clock), went out at phy_tx,
     * and says the next 64 TU slot starts tx_down TU after target_tx and the current AW is number aw_seq (AW
     * aw_seq % 4 of its slot). Real Apple frames show tx_down up to 64 with aw_seq % 4 + tx_down / 16 = 4.
     *
     * Guards against three hardware clock-corruption modes observed on cd88ar:
     *   1. Only frames that carried TLV 0x04 advance peer->last_sync_seq / last_sync_* timestamps.
     *   2. Same-master sync_addr hops (another slave echoing master_counter + 1) go through the minimum-delay
     *      filter instead of blindly snapping to a late RX stamp; strict monotonicity on last_sync_seq prevents
     *      replaying an earlier peer's stale frame if sync_addr flips back.
     *   3. Bogus phy_tx - target_tx > NW_AWDL_MAX_VALID_TX_DELAY_US (8192 us) clamps delay_us to 0 (safe
     *      direction: never fabricates a negative diff) and huge negative jumps (diff < -1 AW) require 2
     *      consecutive fresh frames before moving aw_epoch_us. */
    if (best_peer->has_sync) {
      uint32_t raw_delay_us = (uint32_t)(best_peer->last_sync_phy_tx_us - best_peer->last_sync_target_tx_us);
      uint64_t delay_us = (uint64_t)raw_delay_us;
      bool delay_clamped = false;
      if (delay_us > NW_AWDL_MAX_VALID_TX_DELAY_US) {
        delay_us = 0u;
        delay_clamped = true;
      }
      uint64_t target_us = best_peer->last_sync_rx_ts_us >= delay_us ? best_peer->last_sync_rx_ts_us - delay_us : 0u;
      uint64_t down_us = (uint64_t)best_peer->tx_down_tu * 1024u;
      if (down_us > NW_AWDL_SLOT_US) down_us = NW_AWDL_SLOT_US;
      uint64_t slot_start_us = target_us + down_us >= NW_AWDL_SLOT_US ? target_us + down_us - NW_AWDL_SLOT_US : 0u;
      uint64_t aw_start_us = slot_start_us + (uint64_t)(best_peer->aw_seq % NW_AWDL_SLOT_AWS) * NW_AWDL_AW_US;
      int64_t our_pos = (int64_t)proto->aw_base * (int64_t)NW_AWDL_AW_US +
                        ((int64_t)aw_start_us - (int64_t)proto->aw_epoch_us);
      int64_t their_pos = (int64_t)best_peer->aw_seq * (int64_t)NW_AWDL_AW_US;
      const int64_t wrap = (int64_t)65536 * (int64_t)NW_AWDL_AW_US;
      int64_t diff = (our_pos - their_pos) % wrap;
      if (diff < 0) diff += wrap;
      if (diff > wrap / 2) diff -= wrap;
      /* Minimum-delay filter. Host RX stamps are only ever late (ring processing, up to hundreds of ms), and a
       * late stamp makes diff positive. So a frame with -1 AW <= diff < -hysteresis proves we lag and is adopted
       * at once; huge jumps (diff < -1 AW) require 2 consecutive fresh frames; frames with diff > hysteresis move
       * the clock only if every fresh sync frame says so for NW_AWDL_RESYNC_AHEAD_WINDOW_MS /
       * NW_AWDL_RESYNC_AHEAD_MIN_FRAMES, and then by the smallest drift seen. */
      bool fresh = best_peer->last_sync_seq > proto->last_diff_sync_seq;
      const int64_t hyst = (int64_t)NW_AWDL_RESYNC_HYSTERESIS_US;
      if (master_changed || !proto->has_master_sync) {
        proto->last_diff_rx_ts_us = best_peer->last_sync_rx_ts_us;
        proto->last_diff_sync_seq = best_peer->last_sync_seq;
        proto->has_master_sync = true;
        proto->aw_epoch_us = aw_start_us;
        proto->aw_base = best_peer->aw_seq;
        proto->ahead_win_n = 0u;
        proto->lag_win_n = 0u;
        proto->stats.last_sync_delay_us = raw_delay_us;
        if (raw_delay_us > proto->stats.max_sync_delay_us) proto->stats.max_sync_delay_us = raw_delay_us;
        if (delay_clamped) proto->stats.sync_delay_clamped++;
        proto->stats.resync_count++;
      } else if (fresh) {
        proto->last_diff_rx_ts_us = best_peer->last_sync_rx_ts_us;
        proto->last_diff_sync_seq = best_peer->last_sync_seq;
        proto->stats.last_sync_delay_us = raw_delay_us;
        if (raw_delay_us > proto->stats.max_sync_delay_us) proto->stats.max_sync_delay_us = raw_delay_us;
        if (delay_clamped) proto->stats.sync_delay_clamped++;
        uint64_t mag64 = (uint64_t)(diff < 0 ? -diff : diff);
        if (mag64 > (uint64_t)NW_AWDL_MAX_SAME_MASTER_DIFF_US) {
          proto->stats.resync_suppressed++;
        } else {
          uint32_t mag = (uint32_t)mag64;
          proto->stats.resync_last_diff_us = (int32_t)diff;
          if (mag > proto->stats.resync_max_abs_us) proto->stats.resync_max_abs_us = mag;
          if (mag > 8192u) proto->stats.resync_over_8ms++;
          if (diff < -hyst) {
            proto->ahead_win_n = 0u;
            if (diff < -(int64_t)NW_AWDL_AW_US) {
              if (proto->lag_win_n < 0xffffu) proto->lag_win_n++;
              if (proto->lag_win_n >= 2u) {
                proto->aw_epoch_us = aw_start_us;
                proto->aw_base = best_peer->aw_seq;
                proto->lag_win_n = 0u;
                proto->stats.resync_count++;
              } else {
                proto->stats.resync_suppressed++;
              }
            } else {
              proto->aw_epoch_us = aw_start_us;
              proto->aw_base = best_peer->aw_seq;
              proto->lag_win_n = 0u;
              proto->stats.resync_count++;
            }
          } else if (diff > hyst) {
            proto->lag_win_n = 0u;
            proto->stats.resync_late_held++;
            if (proto->ahead_win_n == 0u) {
              proto->ahead_win_start_ms = now_ms;
              proto->ahead_win_min_us = mag;
            } else if (mag < proto->ahead_win_min_us) {
              proto->ahead_win_min_us = mag;
            }
            if (proto->ahead_win_n < 0xffffu) proto->ahead_win_n++;
            if (proto->ahead_win_n >= NW_AWDL_RESYNC_AHEAD_MIN_FRAMES && now_ms >= proto->ahead_win_start_ms &&
                now_ms - proto->ahead_win_start_ms >= NW_AWDL_RESYNC_AHEAD_WINDOW_MS) {
              proto->aw_epoch_us += proto->ahead_win_min_us;
              proto->ahead_win_n = 0u;
              proto->stats.resync_count++;
              proto->stats.resync_ahead_shift++;
            }
          } else {
            proto->ahead_win_n = 0u;
            proto->lag_win_n = 0u;
            proto->stats.resync_suppressed++;
          }
        }
      }
    }

    /* Adopt elected Apple Master's country code if local regulatory domain is
     * still unset ("XX") so DataPathState (0x0C) country & social map align. */
    if (proto->country_code[0] == 'X' && proto->country_code[1] == 'X' &&
        best_peer->country_code[0] >= 'A' && best_peer->country_code[0] <= 'Z' &&
        best_peer->country_code[1] >= 'A' && best_peer->country_code[1] <= 'Z' &&
        !(best_peer->country_code[0] == 'X' && best_peer->country_code[1] == 'X')) {
      proto->country_code[0] = best_peer->country_code[0];
      proto->country_code[1] = best_peer->country_code[1];
    }

    /* Always adopt an elected Apple Master's supported channel sequence even when
     * wifip2pd configured a local default SYNC_CHANSEQ (keep >= 4 free slots out
     * of 16 so primary STA en0 is never starved, and spread idle slots across the
     * superframe instead of clumping on slots 0..3). */
    if (best_peer->has_chanseq) {
      uint8_t adopted_active[NW_AWDL_CHANSEQ_LEN];
      uint8_t adopted_idle[NW_AWDL_CHANSEQ_LEN];
      memset(adopted_active, 0, sizeof(adopted_active));
      memset(adopted_idle, 0, sizeof(adopted_idle));
      uint8_t active_used = 0u;
      uint8_t idle_used = 0u;
      uint32_t pref_5g = 0u;
      uint8_t reg_5g = country_primary_5g_channel(proto);
      /* Slot 0 must never go out empty. macOS 27 IO80211AWDLPeer::updateAwdlChanSeq returns -3 when the first
       * channel of a peer's sequence is 0, and the frame is then dropped as an AWDL AF parse error (reason=1).
       * Apple devices put their Wi-Fi infrastructure channel in their sequence (e.g. ch 4 or ch 44 in CN, where
       * only ch 6 and ch 149 are AWDL social channels); filter strictly by the country's social channels so
       * infra(44) never hijacks CN's 5 GHz master channel (CC:149) or starves slots 2/8/10. */
      uint8_t slot0_fill = 0u;
      for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN; ++i) {
        uint8_t ch = best_peer->chanseq[i];
        uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
        if (freq == 0u || !nw_awdl_is_supported_channel(freq) || !is_country_social_channel(proto, ch)) continue;
        if (freq >= 5180u) {
          slot0_fill = ch;
          break;
        }
        if (slot0_fill == 0u) slot0_fill = ch;
      }
      if (slot0_fill == 0u) slot0_fill = reg_5g;
      for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN; ++i) {
        uint8_t ch = best_peer->chanseq[i];
        uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
        if (freq == 0u || !nw_awdl_is_supported_channel(freq) || !is_country_social_channel(proto, ch)) {
          if (i != 0u || slot0_fill == 0u) continue;
          ch = slot0_fill;
          freq = nw_awdl_chan_to_freq(ch);
        }
        if (freq >= 5180u && pref_5g == 0u) pref_5g = freq;
        if (active_used < 12u) {
          adopted_active[i] = ch;
          active_used++;
        }
      }
      /* Preserve social ch 6 (slot 8) and a valid 5 GHz social channel in Apple's canonical slots (0, 2, 10)
       * when the Master omitted them (iPhone SDB ch 40, or a CN peer whose slots were all infra ch 44). */
      bool has_ch6_master = false;
      bool has_5g_master = false;
      for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN; ++i) {
        if (adopted_active[i] == 6u) has_ch6_master = true;
        if (adopted_active[i] != 0u && adopted_active[i] != 6u) has_5g_master = true;
      }
      if (!has_ch6_master && adopted_active[8] == 0u && active_used < 12u) {
        adopted_active[8] = 6u;
        active_used++;
      }
      if (!has_5g_master && reg_5g != 0u) {
        if (adopted_active[0] == 0u && active_used < 12u) { adopted_active[0] = reg_5g; active_used++; }
        if (adopted_active[2] == 0u && active_used < 12u) { adopted_active[2] = reg_5g; active_used++; }
        if (adopted_active[10] == 0u && active_used < 12u) { adopted_active[10] = reg_5g; active_used++; }
        if (pref_5g == 0u) pref_5g = nw_awdl_chan_to_freq(reg_5g);
      } else if (adopted_active[2] == 0u && adopted_active[10] == 0u && reg_5g != 0u && active_used + 2u <= 12u) {
        /* Master only had non-canonical 5 GHz slots (or slot 0 fallback): ensure canonical slots 2 & 10 overlap. */
        adopted_active[2] = reg_5g;
        adopted_active[10] = reg_5g;
        active_used += 2u;
      }
      /* 当 Master 自身处于多槽活跃态（>= 8 个非零槽，如连了路由器的 Apple 设备）时，展开我方其余非 slot-8 活跃空槽，
       * 为本机默认与回退提供 15/16 5 GHz 覆盖；低功耗稀疏 Master（< 8 槽）则维持原稀疏槽。 */
      uint8_t peer_nonzero = 0u;
      for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
        if (best_peer->chanseq[i] != 0u) peer_nonzero++;
      }
      if (peer_nonzero >= 8u) {
        uint8_t fill_5g = (pref_5g != 0u) ? nw_awdl_freq_to_chan(pref_5g) : reg_5g;
        if (fill_5g != 0u) {
          for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
            if (i != 8u && adopted_active[i] == 0u) {
              adopted_active[i] = fill_5g;
              active_used++;
            }
          }
        }
      }
      /* First pass for idle: prioritize Apple's canonical Low-Power/Discovery social slots (0, 2, 8, 10). */
      static const uint8_t kCanonicalIdleSlots[4] = {0u, 2u, 8u, 10u};
      for (size_t k = 0; k < 4u && idle_used < 4u; ++k) {
        uint8_t s = kCanonicalIdleSlots[k];
        uint8_t ch = best_peer->chanseq[s];
        uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
        if (freq != 0u && nw_awdl_is_supported_channel(freq) && is_country_social_channel(proto, ch)) {
          adopted_idle[s] = ch;
          idle_used++;
        } else if (s == 0u && slot0_fill != 0u) {
          adopted_idle[0] = slot0_fill;
          idle_used++;
        }
      }
      /* Second pass: sample quarter-superframe slots (4, 12) then any remaining social slots up to 4. */
      static const uint8_t kQuarterFallback[2] = {4u, 12u};
      for (size_t k = 0; k < 2u && idle_used < 4u; ++k) {
        uint8_t s = kQuarterFallback[k];
        if (adopted_idle[s] != 0u) continue;
        uint8_t ch = best_peer->chanseq[s];
        uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
        if (freq != 0u && nw_awdl_is_supported_channel(freq) && is_country_social_channel(proto, ch)) {
          adopted_idle[s] = ch;
          idle_used++;
        }
      }
      for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN && idle_used < 4u; ++i) {
        if (adopted_idle[i] != 0u) continue;
        uint8_t ch = best_peer->chanseq[i];
        uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
        if (freq != 0u && nw_awdl_is_supported_channel(freq) && is_country_social_channel(proto, ch)) {
          adopted_idle[i] = ch;
          idle_used++;
        }
      }
      /* Guarantee idle schedule also retains ch 6 (slot 8) and canonical 5 GHz slots (2, 10) when missing. */
      bool idle_has_ch6 = false;
      bool idle_has_5g = false;
      for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN; ++i) {
        if (adopted_idle[i] == 6u) idle_has_ch6 = true;
        if (adopted_idle[i] != 0u && adopted_idle[i] != 6u) idle_has_5g = true;
      }
      if (!idle_has_ch6 && adopted_idle[8] == 0u) {
        if (idle_used >= 4u) {
          for (size_t i = NW_AWDL_CHANSEQ_LEN; i > 0u; --i) {
            size_t idx = i - 1u;
            if (idx == 0u || idx == 2u || idx == 8u || idx == 10u) continue;
            if (adopted_idle[idx] != 0u) {
              adopted_idle[idx] = 0u;
              idle_used--;
              break;
            }
          }
        }
        if (idle_used < 4u) {
          adopted_idle[8] = 6u;
          idle_used++;
        }
      }
      if (reg_5g != 0u && (!idle_has_5g || (adopted_idle[2] == 0u && adopted_idle[10] == 0u))) {
        if (adopted_idle[2] == 0u && idle_used < 4u) { adopted_idle[2] = reg_5g; idle_used++; }
        if (adopted_idle[10] == 0u && idle_used < 4u) { adopted_idle[10] = reg_5g; idle_used++; }
      }
      if (active_used > 0u) {
        memcpy(proto->active_chanseq, adopted_active, sizeof(adopted_active));
        if (idle_used > 0u) {
          memcpy(proto->idle_chanseq, adopted_idle, sizeof(adopted_idle));
        }
        if (pref_5g != 0u) {
          proto->preferred_5g_freq_mhz = pref_5g;
        }
      }
    }
  } else if (parent_changed) {
    /* Reverted to self-master: restore configured or country-default schedule. */
    proto->has_master_sync = false;
    proto->ahead_win_n = 0u;
    proto->lag_win_n = 0u;
    if (proto->custom_chanseq) {
      memcpy(proto->idle_chanseq, proto->configured_idle_chanseq, sizeof(proto->idle_chanseq));
      memcpy(proto->active_chanseq, proto->configured_active_chanseq, sizeof(proto->active_chanseq));
      if (proto->configured_5g_freq_mhz != 0u) {
        proto->preferred_5g_freq_mhz = proto->configured_5g_freq_mhz;
      }
    } else {
      reset_default_schedules(proto);
    }
  }
}

int nw_awdl_proto_ingest_rx(struct nw_awdl_proto *proto, const struct nw_awdl_rx_meta *meta,
                            const uint8_t *frame, size_t len, uint64_t now_ms) {
  if (!proto || !proto->enabled || !meta || !frame) {
    return -1;
  }
  if ((size_t)meta->tlv_offset + (size_t)meta->tlv_len > len) {
    proto->stats.rx_malformed++;
    return -1;
  }
  if (memcmp(meta->sa, proto->self_mac, 6u) == 0) {
    return 0; /* Ignore self-echo */
  }
  if (meta->awdl_subtype == NW_AWDL_SUBTYPE_PSF) {
    proto->stats.rx_psf++;
  } else if (meta->awdl_subtype == NW_AWDL_SUBTYPE_MIF) {
    proto->stats.rx_mif++;
  }
  /* Auxiliary Apple AWDL Action subtypes (carrying 0x01/0x02/0x06 service TLVs)
   * refresh peer liveness and parse any sync/service TLVs without counting as malformed. */

  struct nw_awdl_peer *peer = find_or_alloc_peer(proto, meta->sa, now_ms);
  peer->rssi_dbm = meta->rssi_dbm;
  peer->last_freq_mhz = meta->freq_mhz;
  peer->last_seen_ms = now_ms;
  peer->last_rx_ts_us = meta->rx_ts_us;
  peer->last_phy_tx_us = meta->phy_tx_time_us;
  peer->last_target_tx_us = meta->target_tx_time_us;
  bool got_sync = parse_peer_tlvs(peer, frame + meta->tlv_offset, meta->tlv_len);
  if (got_sync) {
    peer->last_sync_seq = ++proto->sync_rx_seq;
    peer->last_sync_rx_ts_us = meta->rx_ts_us;
    peer->last_sync_phy_tx_us = meta->phy_tx_time_us;
    peer->last_sync_target_tx_us = meta->target_tx_time_us;
  }
  note_rx_alignment(proto, peer, meta);
  if (got_sync) {
    uint16_t next_aw = (uint16_t)(peer->aw_seq + 1u);
    proto->stats.last_rx_aw_seq = peer->aw_seq;
    proto->stats.last_rx_tx_down = peer->tx_down_tu;
    proto->stats.last_rx_next_ch = peer->last_next_ch;
    proto->stats.last_rx_c4 = peer->has_chanseq ? peer->chanseq[(next_aw / NW_AWDL_SLOT_AWS) % NW_AWDL_CHANSEQ_LEN] : 0u;
    proto->stats.last_rx_c1 = peer->has_chanseq ? peer->chanseq[next_aw % NW_AWDL_CHANSEQ_LEN] : 0u;
  }

  nw_awdl_proto_recompute_election(proto, now_ms);
  if (peer->has_sync) {
    uint32_t f = nw_awdl_proto_current_freq_mhz(proto, now_ms);
    proto->stats.last_rx_our_ch = f ? nw_awdl_freq_to_chan(f) : 0u;
  }
  return 0;
}

uint32_t nw_awdl_proto_expire_peers(struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto) return 0u;
  uint32_t expired = 0u;
  for (size_t i = 0; i < NW_AWDL_MAX_PEERS; ++i) {
    if (!proto->peers[i].in_use) continue;
    if (now_ms >= proto->peers[i].last_seen_ms &&
        (now_ms - proto->peers[i].last_seen_ms) >= NW_AWDL_PEER_EXPIRY_MS) {
      memset(&proto->peers[i], 0, sizeof(proto->peers[i]));
      if (proto->peer_count > 0u) proto->peer_count--;
      proto->stats.peers_expired++;
      expired++;
    }
  }
  if (expired > 0u) {
    nw_awdl_proto_recompute_election(proto, now_ms);
  }
  return expired;
}

static int append_tlv(uint8_t *buf, size_t cap, size_t *pos, uint8_t type, const uint8_t *val, uint16_t len) {
  if (*pos + NW_AWDL_TLV_HDR_LEN + len > cap) return -1;
  buf[*pos] = type;
  put_le16(buf + *pos + 1u, len);
  if (len > 0u && val) {
    memcpy(buf + *pos + NW_AWDL_TLV_HDR_LEN, val, len);
  }
  *pos += NW_AWDL_TLV_HDR_LEN + len;
  return 0;
}

static bool tlvs_find_type(const uint8_t *tlvs, size_t len, uint8_t target_type,
                           const uint8_t **out_rec, size_t *out_rec_len) {
  size_t pos = 0u;
  while (pos + NW_AWDL_TLV_HDR_LEN <= len) {
    uint8_t t = tlvs[pos];
    uint16_t l = get_le16(tlvs + pos + 1u);
    size_t rlen = NW_AWDL_TLV_HDR_LEN + (size_t)l;
    if (rlen > len - pos) break;
    if (t == target_type) {
      if (out_rec) *out_rec = tlvs + pos;
      if (out_rec_len) *out_rec_len = rlen;
      return true;
    }
    pos += rlen;
  }
  return false;
}

static void encode_chanseq_body_bw(const uint8_t seq[NW_AWDL_CHANSEQ_LEN], uint8_t out[6u + NW_AWDL_CHANSEQ_LEN * 2u], uint8_t bw_mhz) {
  memset(out, 0, 6u + NW_AWDL_CHANSEQ_LEN * 2u);
  out[0] = (uint8_t)(NW_AWDL_CHANSEQ_LEN - 1u);
  out[1] = NW_AWDL_CHANSEQ_ENC_OPCLASS; /* 3 = Apple IEEE opclass encoding */
  out[2] = 0u;
  out[3] = 3u; /* step count */
  put_le16(out + 4u, 0xffffu);
  for (size_t i = 0; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    uint8_t ch = seq[i];
    out[6u + i * 2u] = ch;
    out[6u + i * 2u + 1u] = ch ? nw_awdl_freq_to_opclass_bw(nw_awdl_chan_to_freq(ch), bw_mhz) : 0u;
  }
}

static int build_sync_action(struct nw_awdl_proto *proto, uint8_t subtype, uint64_t now_us,
                             uint8_t *out_frame, size_t out_cap, size_t *out_len) {
  if (!proto || !out_frame || !out_len) return -1;
  if (out_cap < NW_AWDL_MIN_ACTION_FRAME_LEN) return -1;

  uint64_t now_ms = now_us / 1000ULL;
  size_t max_frame = out_cap < NW_AWDL_MAX_FRAME_LEN ? out_cap : NW_AWDL_MAX_FRAME_LEN;
  uint8_t *tlvs = out_frame + NW_AWDL_MIN_ACTION_FRAME_LEN;
  size_t tlv_cap = max_frame - NW_AWDL_MIN_ACTION_FRAME_LEN;
  size_t tlen = 0u;

  uint8_t eff_seq[NW_AWDL_CHANSEQ_LEN];
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    eff_seq[i] = effective_slot_chan(proto, (uint8_t)i, now_ms);
  }
  uint8_t master_ch = nw_awdl_proto_master_channel(proto);
  uint8_t cs_v[6u + NW_AWDL_CHANSEQ_LEN * 2u];
  uint8_t bw_mhz = (proto->vht80_enabled && !(proto->omit_mask & NW_AWDL_OMIT_OPCLASS_80)) ? 80u : 20u;
  encode_chanseq_body_bw(eff_seq, cs_v, bw_mhz);

  /* 1. Synchronization Parameters TLV (0x04, 33 B sync header + 38 B embedded ChanSeq = 71 B) */
  uint8_t sync_v[33u + sizeof(cs_v)];
  memset(sync_v, 0, sizeof(sync_v));
  /* Timing from our AW clock (synced to the parent when we have one): the current AW number, the TU from
   * now (target TX time) to the next 64 TU slot, and that slot's channel in the advertised sequence. */
  uint64_t cur_aw = nw_awdl_proto_aw_index(proto, now_us);
  uint64_t into_aw_us = (now_us >= proto->aw_epoch_us ? now_us - proto->aw_epoch_us : 0u) % NW_AWDL_AW_US;
  uint64_t into_slot_us = (cur_aw % NW_AWDL_SLOT_AWS) * NW_AWDL_AW_US + into_aw_us;
  uint16_t tx_down = (uint16_t)((NW_AWDL_SLOT_US - into_slot_us + 1023u) / 1024u);
  uint8_t next_ch = eff_seq[((cur_aw / NW_AWDL_SLOT_AWS) + 1u) % NW_AWDL_CHANSEQ_LEN];
  proto->aw_seq = (uint16_t)cur_aw;
  sync_v[0] = next_ch ? next_ch : master_ch;  /* next AW channel */
  put_le16(sync_v + 1u, tx_down);              /* tx_down_counter */
  sync_v[3] = master_ch;                       /* master channel */
  sync_v[4] = 0u;                              /* guard time */
  put_le16(sync_v + 5u, NW_AWDL_AW_PERIOD_TU); /* AW period */
  put_le16(sync_v + 7u, 110u);                 /* AF period */
  put_le16(sync_v + 9u, 0x1800u);              /* AWDL sync flags */
  put_le16(sync_v + 11u, NW_AWDL_AW_PERIOD_TU);/* AW ext length */
  put_le16(sync_v + 13u, NW_AWDL_AW_PERIOD_TU);/* AW common length */
  put_le16(sync_v + 15u, NW_AWDL_AW_PERIOD_TU);/* remaining AW length */
  sync_v[17] = 3u;                             /* min ext */
  sync_v[18] = 3u;                             /* max ext multicast */
  sync_v[19] = 3u;                             /* max ext unicast */
  sync_v[20] = 3u;                             /* max ext AF */
  memcpy(sync_v + 21u, proto->election.master_addr, 6u);
  sync_v[27] = proto->presence_mode;
  sync_v[28] = 0u;                             /* reserved */
  put_le16(sync_v + 29u, proto->aw_seq);
  put_le16(sync_v + 31u, 0u);                  /* ap_beacon_alignment_delta */
  memcpy(sync_v + 33u, cs_v, sizeof(cs_v));
  if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_SYNCPARAMS, sync_v, sizeof(sync_v)) != 0) return -1;

  /* 2. Channel Sequence TLV (0x12, 6 + 32 = 38 bytes, opclass encoding=3) */
  if (!(proto->omit_mask & NW_AWDL_OMIT_CHANSEQ) &&
      append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_CHANSEQ, cs_v, sizeof(cs_v)) != 0) return -1;

  /* 3. Election Parameters v1 TLV (0x05, 21 bytes like Apple's): flags, id, distance, unknown, master(6),
   *    master metric, self metric, 2 unknown bytes (OWL / Wireshark layout). It used to be 23 bytes with the master
   *    counter at +11, so a peer read the master counter as the master metric: harmless while we were our own
   *    master, but once synced to an Apple master its counter (tens of thousands) went there, and macOS logged
   *    "AWDL AF parse error ... reason=1" for runs of frames (cd88ac). */
  uint8_t el1[21];
  memset(el1, 0, sizeof(el1));
  el1[0] = proto->election.flags;
  put_le16(el1 + 1u, proto->election.id);
  el1[3] = (uint8_t)(proto->election.dist_to_master & 0xffu);
  el1[4] = 0u;
  memcpy(el1 + 5u, proto->election.master_addr, 6u);
  put_le32(el1 + 11u, proto->election.master_metric);
  put_le32(el1 + 15u, proto->election.self_metric);
  if (!(proto->omit_mask & NW_AWDL_OMIT_ELECTION) &&
      append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ELECTION, el1, sizeof(el1)) != 0) return -1;

  /* 4. Election Parameters v2 TLV (0x18, 40 bytes): master, sync parent, master counter, distance, master metric,
   *    self metric, unknown (0), reserved (0), self counter. The self counter used to sit at +28 with +36 left 0, and
   *    macOS logged "AWDL AF parse error ... reason=1" for runs of frames carrying it (none while it was left out). */
  uint8_t el2[40];
  memset(el2, 0, sizeof(el2));
  memcpy(el2 + 0u, proto->election.master_addr, 6u);
  memcpy(el2 + 6u, proto->election.sync_addr, 6u);
  put_le32(el2 + 12u, proto->election.master_counter);
  put_le32(el2 + 16u, (uint32_t)proto->election.dist_to_master);
  put_le32(el2 + 20u, proto->election.master_metric);
  put_le32(el2 + 24u, proto->election.self_metric);
  put_le32(el2 + 36u, proto->election.self_counter);
  if (!(proto->omit_mask & NW_AWDL_OMIT_ELECTION_V2) &&
      append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ELECTION_V2, el2, sizeof(el2)) != 0) return -1;

  /* 5. Data Path State TLV (0x0C, 13 bytes: 2 B flags + 3 B country + 2 B social map + 6 B AWDL addr;
   *    verified against 26C5035r IO80211AWDLPeer::parseAwdlDataPathTLVAndTakeAction). */
  uint8_t dp[13];
  memset(dp, 0, sizeof(dp));
  /* 0x0800 data-path | 0x0200 AirDrop | 0x0100 UMA | 0x0020 unicast | 0x0002 AWDL addr present
   * (bit 0 infra_info=0, bit 2=0, bit 12=0, bit 15=0 -> exact value length = 7 + 6 = 13 B). */
  put_le16(dp + 0u, 0x0b22u);
  dp[2] = (uint8_t)proto->country_code[0];
  dp[3] = (uint8_t)proto->country_code[1];
  dp[4] = 0u;
  uint16_t social_map = is_country_cn(proto->country_code) ? 0x0005u
                      : (is_country_ch44_primary_only(proto->country_code) ? 0x0003u : 0x0007u);
  put_le16(dp + 5u, social_map); /* bit0=ch6, bit1=ch44, bit2=ch149 */
  memcpy(dp + 7u, proto->self_mac, 6u);
  if (!(proto->omit_mask & NW_AWDL_OMIT_DATA_PATH) &&
      append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_DATA_PATH_STATE, dp, sizeof(dp)) != 0) return -1;

  /* 5b. Enhanced Data Rate Capabilities TLV (0x07, 20 B like Apple's buildEnhDataRateTlv): 00 00, then an HT
   * Capabilities element body cut to 18 B (capabilities info, A-MPDU parameters, MCS set without its last reserved
   * byte). The Mac's parseHTCapTLV marks the peer HT-capable from it; without that, addPeerToFWCache refuses the
   * peer ("have HTorVHT:0") and no unicast reaches us. 20 MHz only (the channel sequence uses 20 MHz classes),
   * SM power save disabled, short GI at 20 MHz, RX MCS 0-7, no aggregation limits. */
  if (!(proto->omit_mask & NW_AWDL_OMIT_HT_CAPS)) {
    uint8_t ht[20];
    memset(ht, 0, sizeof(ht));
    if (proto->vht80_enabled) {
      put_le16(ht + 2u, 0x006eu); /* 40 MHz + SM PS disabled + SGI 20/40 */
      ht[4] = 0x17u;              /* A-MPDU: 64 KB (3), min MPDU spacing 2 us (5 -> 0x17) */
      ht[5] = 0xffu;              /* RX MCS bitmask: MCS 0-7 */
      ht[6] = 0xffu;              /* RX MCS bitmask: MCS 8-15 (2SS) */
    } else {
      put_le16(ht + 2u, 0x002cu); /* SM PS disabled (bits 2-3), SGI 20 MHz (bit 5) */
      ht[4] = 0x00u;              /* A-MPDU: 8 KB, no spacing restriction */
      ht[5] = 0xffu;              /* RX MCS bitmask: MCS 0-7 */
    }
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ENH_DATA_RATE_CAPS, ht, sizeof(ht)) != 0) return -1;
  }

  /* 5c. 802.11 VHT Capabilities IE TLV (0x11, 14 B): 2SS VHT80 SGI80 RX/TX MCS 0-9 (866.7 Mbps). */
  if (proto->vht80_enabled && !(proto->omit_mask & NW_AWDL_OMIT_VHT_CAPS)) {
    uint8_t vht[14];
    memset(vht, 0, sizeof(vht));
    vht[0] = 0xbfu; /* Element ID 191: VHT Capabilities */
    vht[1] = 0x0cu; /* Length 12 */
    put_le32(vht + 2u, 0x038001b2u); /* MaxMPDU=11454 | RXLDPC | SGI80 | TXSTBC | RXSTBC1 | MaxAMPDUexp=7 */
    put_le16(vht + 6u, 0xfffau);     /* RX MCS Map: 2SS MCS 0-9 */
    put_le16(vht + 8u, 0x0363u);     /* RX Highest: 867 Mbps */
    put_le16(vht + 10u, 0xfffau);    /* TX MCS Map: 2SS MCS 0-9 */
    put_le16(vht + 12u, 0x0363u);    /* TX Highest: 867 Mbps */
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_IEEE80211_CNTNR, vht, sizeof(vht)) != 0) return -1;
  }

  /* 6. Service Parameters TLV (0x06, Apple 9..41 B value layout per buildServiceParamTlv).
   *    Always emit caller's explicit 0x06 (carrying wifip2pd SUI + service hash bitmap) here
   *    so it appears in every PSF/MIF even if 0x01/0x02 service TLVs span multiple frames. */
  const uint8_t *caller_sp = NULL;
  size_t caller_sp_len = 0u;
  if (proto->omit_mask & NW_AWDL_OMIT_SERVICE_PARAMS) {
    /* diagnostic: no 0x06 */
  } else if (proto->service_tlv_len > 0u &&
      tlvs_find_type(proto->service_tlvs, proto->service_tlv_len, NW_AWDL_TLV_SERVICE_PARAMS,
                     &caller_sp, &caller_sp_len)) {
    if (caller_sp_len <= tlv_cap - tlen) {
      memcpy(tlvs + tlen, caller_sp, caller_sp_len);
      tlen += caller_sp_len;
    } else {
      return -1;
    }
  } else {
    size_t sp_len = 0u;
    if (nw_awdl_build_service_params_tlv(proto->service_sui, 0u, NULL,
                                         tlvs + tlen, tlv_cap - tlen, &sp_len) != 0)
      return -1;
    tlen += sp_len;
  }

  /* 7. ARPA TLV (0x10) on MIF frames: flags, one DNS label (the host name) and a DNS compression pointer
   * 0xC00C closing the name (".local"), as the open AWDL implementation sends it. Without the pointer macOS
   * logged "AWDL AF parse error ... reason=1" for runs of our frames, recovering on the occasional PSF.
   * omit_arpa (diagnostic) leaves the TLV out. */
  if (subtype == NW_AWDL_SUBTYPE_MIF && proto->hostname[0] != '\0' && !proto->omit_arpa) {
    size_t hlen = 0u;
    while (hlen + 1u < sizeof(proto->hostname) && proto->hostname[hlen] != '\0') hlen++;
    uint8_t arpa[4u + sizeof(proto->hostname)];
    arpa[0] = 0x03u; /* ARPA flags */
    arpa[1] = (uint8_t)hlen;
    memcpy(arpa + 2u, proto->hostname, hlen);
    arpa[2u + hlen] = 0xc0u;
    arpa[3u + hlen] = 0x0cu;
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ARPA, arpa, (uint16_t)(4u + hlen)) != 0) return -1;
  }

  /* 8. Version TLV (0x15, 2 bytes): the Mac's own protocol version, see NW_AWDL_TLV_VERSION_VALUE. */
  uint8_t ver[2] = {NW_AWDL_TLV_VERSION_VALUE, NW_AWDL_DEVCLASS_IOS}   /* zeta: this is an iPhone */;
  if (!(proto->omit_mask & NW_AWDL_OMIT_VERSION) &&
      append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_VERSION, ver, sizeof(ver)) != 0) return -1;

  /* 9. Caller-supplied DNS-SD / Service TLVs (0x01/0x02; 0x06 already emitted in step 6).
   *    Pack TLV-by-TLV up to tlv_cap with a rotating cursor so oversized sets never drop all TLVs. */
  if (proto->service_tlv_len > 0u && !(proto->omit_mask & NW_AWDL_OMIT_SERVICE_TLVS)) {
    size_t slen = proto->service_tlv_len;
    size_t start = proto->service_tlv_cursor;
    if (start >= slen) start = 0u;
    size_t pos = start;
    bool packed_any = false;
    bool wrapped = false;
    while (pos + NW_AWDL_TLV_HDR_LEN <= slen) {
      uint8_t tt = proto->service_tlvs[pos];
      uint16_t tl = get_le16(proto->service_tlvs + pos + 1u);
      size_t rlen = NW_AWDL_TLV_HDR_LEN + (size_t)tl;
      if (rlen > slen - pos) {
        pos = slen;
        break;
      }
      if (tt == NW_AWDL_TLV_SERVICE_PARAMS) {
        pos += rlen;
        continue;
      }
      if (rlen <= tlv_cap - tlen) {
        memcpy(tlvs + tlen, proto->service_tlvs + pos, rlen);
        tlen += rlen;
        packed_any = true;
        pos += rlen;
      } else {
        if (!packed_any && start != 0u && !wrapped) {
          pos = 0u;
          start = 0u;
          wrapped = true;
          continue;
        }
        break;
      }
    }
    if (pos >= slen) {
      proto->service_tlv_cursor = 0u;
    } else {
      proto->service_tlv_cursor = (uint16_t)pos;
    }
  }

  struct nw_awdl_action_tx_params params;
  memset(&params, 0, sizeof(params));
  memset(params.da, 0xff, 6u);
  memcpy(params.sa, proto->self_mac, 6u);
  memcpy(params.bssid, nw_awdl_default_bssid, 6u);
  params.seq_num = proto->action_seq++ & 0x0fffu;
  params.version = NW_AWDL_VERSION_1_0;
  params.subtype = subtype;
  params.phy_tx_time_us = (uint32_t)now_us;
  params.target_tx_time_us = (uint32_t)now_us;
  params.tlv_payload = tlvs;
  params.tlv_len = tlen;

  int rc = nw_awdl_build_action_frame(&params, out_frame, out_cap, out_len);
  if (rc == 0) {
    if (subtype == NW_AWDL_SUBTYPE_PSF) {
      proto->stats.tx_psf++;
      proto->last_psf_ms = now_ms;
    } else {
      proto->stats.tx_mif++;
      proto->last_mif_ms = now_ms;
    }
  }
  return rc;
}

int nw_awdl_proto_build_psf(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len) {
  return build_sync_action(proto, NW_AWDL_SUBTYPE_PSF, now_us, out_frame, out_cap, out_len);
}

int nw_awdl_proto_build_mif(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len) {
  return build_sync_action(proto, NW_AWDL_SUBTYPE_MIF, now_us, out_frame, out_cap, out_len);
}

int nw_awdl_data_encap(struct nw_awdl_proto *proto, const uint8_t *eth_frame, size_t eth_len,
                       uint8_t *out_dot11, size_t out_cap, size_t *out_len) {
  if (!proto || !eth_frame || !out_dot11 || !out_len) return -1;
  if (eth_len < 14u || eth_len > NW_AWDL_MAX_ETH_FRAME) return -1;

  size_t payload_len = eth_len - 14u;
  size_t total = NW_IEEE80211_HDR_LEN + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN + payload_len;
  if (total > out_cap) return -1;

  uint16_t ethertype = get_be16(eth_frame + 12u);

  /* 802.11 Data Header (ToDS=0, FromDS=0, IBSS/AWDL addressing) */
  put_le16(out_dot11 + 0u, NW_IEEE80211_FC_DATA);
  put_le16(out_dot11 + 2u, 0u);
  memcpy(out_dot11 + 4u, eth_frame + 0u, 6u);         /* Addr1 = DA */
  memcpy(out_dot11 + 10u, proto->self_mac, 6u);       /* Addr2 = SA (local AWDL MAC) */
  memcpy(out_dot11 + 16u, nw_awdl_default_bssid, 6u); /* Addr3 = AWDL BSSID */
  put_le16(out_dot11 + 22u, (uint16_t)((proto->data_seq & 0x0fffu) << 4));

  /* Apple AWDL LLC/SNAP header: AA AA 03 00 17 F2 08 00 */
  uint8_t *llc = out_dot11 + NW_IEEE80211_HDR_LEN;
  llc[0] = 0xaau;
  llc[1] = 0xaau;
  llc[2] = 0x03u;
  llc[3] = NW_AWDL_OUI_0;
  llc[4] = NW_AWDL_OUI_1;
  llc[5] = NW_AWDL_OUI_2;
  llc[6] = NW_AWDL_ACTION_TYPE;
  llc[7] = 0x00u;

  /* 8-byte Apple AWDL Data Subheader: head(0x03, 0x04), seq_le16, pad(0), ethertype_be16 */
  uint8_t *sub = llc + NW_AWDL_LLC_LEN;
  sub[0] = 0x03u;
  sub[1] = 0x04u;
  put_le16(sub + 2u, proto->data_seq++);
  sub[4] = 0x00u;
  sub[5] = 0x00u;
  put_be16(sub + 6u, ethertype);

  if (payload_len > 0u) {
    memcpy(sub + NW_AWDL_DATA_SUBHDR_LEN, eth_frame + 14u, payload_len);
  }
  *out_len = total;
  proto->stats.tx_data++;
  return 0;
}

int nw_awdl_data_encap_qos(struct nw_awdl_proto *proto, const uint8_t *eth_frame, size_t eth_len,
                           uint8_t tid, uint8_t *out_dot11, size_t out_cap, size_t *out_len) {
  if (!proto || !eth_frame || !out_dot11 || !out_len) return -1;
  if (eth_len < 14u || eth_len > NW_AWDL_MAX_ETH_FRAME) return -1;

  size_t payload_len = eth_len - 14u;
  size_t total = NW_IEEE80211_HDR_LEN + 2u + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN + payload_len;
  if (total > out_cap) return -1;

  uint16_t ethertype = get_be16(eth_frame + 12u);

  /* 802.11 QoS Data Header (26 B, ToDS=0, FromDS=0, HW TCL will strip QoS Ctl on NATIVE_WIFI or keep on RAW) */
  put_le16(out_dot11 + 0u, (uint16_t)(NW_IEEE80211_FC_DATA | NW_IEEE80211_STYPE_QOS_DATA));
  put_le16(out_dot11 + 2u, 0u);
  memcpy(out_dot11 + 4u, eth_frame + 0u, 6u);         /* Addr1 = DA */
  memcpy(out_dot11 + 10u, proto->self_mac, 6u);       /* Addr2 = SA */
  memcpy(out_dot11 + 16u, nw_awdl_default_bssid, 6u); /* Addr3 = AWDL BSSID */
  put_le16(out_dot11 + 22u, (uint16_t)((proto->data_seq & 0x0fffu) << 4));
  put_le16(out_dot11 + 24u, (uint16_t)(tid & 0x07u));

  /* Apple AWDL LLC/SNAP header: AA AA 03 00 17 F2 08 00 */
  uint8_t *llc = out_dot11 + NW_IEEE80211_HDR_LEN + 2u;
  llc[0] = 0xaau;
  llc[1] = 0xaau;
  llc[2] = 0x03u;
  llc[3] = NW_AWDL_OUI_0;
  llc[4] = NW_AWDL_OUI_1;
  llc[5] = NW_AWDL_OUI_2;
  llc[6] = NW_AWDL_ACTION_TYPE;
  llc[7] = 0x00u;

  /* 8-byte Apple AWDL Data Subheader */
  uint8_t *sub = llc + NW_AWDL_LLC_LEN;
  sub[0] = 0x03u;
  sub[1] = 0x04u;
  put_le16(sub + 2u, proto->data_seq++);
  sub[4] = 0x00u;
  sub[5] = 0x00u;
  put_be16(sub + 6u, ethertype);

  if (payload_len > 0u) {
    memcpy(sub + NW_AWDL_DATA_SUBHDR_LEN, eth_frame + 14u, payload_len);
  }
  *out_len = total;
  proto->stats.tx_data++;
  return 0;
}

int nw_awdl_llc_payload_to_eth(const uint8_t da[6], const uint8_t sa[6],
                               const uint8_t *llc, size_t llc_len,
                               uint8_t *out_eth, size_t out_cap, size_t *out_len) {
  if (!da || !sa || !llc || !out_eth || !out_len) return -1;
  if (llc_len < NW_AWDL_LLC_LEN) return -1;
  if (llc[0] != 0xaau || llc[1] != 0xaau || llc[2] != 0x03u) return -1;

  /* 原厂 macOS/iOS 802.11 TX 桥在内层 802.3 AWDL 载荷 > 1500 B（即 IPv6 1485..1500 B，
   * 内层长度 1501..1516 B = 0x05dd..0x05ec < 0x0600）或 A-MSDU 子帧中，会在内层 LLC/SNAP
   * 前包裹一层 8 B RFC 1042 / 802.1H 头（SNAP PID 为内层 802.3 字节长度 < 0x0600）。 */
  if (llc_len >= 16u &&
      llc[3] == 0x00u && llc[4] == 0x00u && (llc[5] == 0x00u || llc[5] == 0xf8u)) {
    uint16_t outer_pid = get_be16(llc + 6u);
    if (outer_pid >= 16u && outer_pid < 0x0600u) {
      size_t avail = llc_len - 8u;
      size_t inner_len = (size_t)outer_pid < avail ? (size_t)outer_pid : avail;
      if (inner_len >= 16u &&
          llc[8] == 0xaau && llc[9] == 0xaau && llc[10] == 0x03u) {
        llc += 8u;
        llc_len = inner_len;
      } else if (inner_len >= 14u + 16u &&
                 llc[22] == 0xaau && llc[23] == 0xaau && llc[24] == 0x03u) {
        da = llc + 8u;
        sa = llc + 14u;
        llc += 22u;
        llc_len = inner_len - 14u;
      }
    }
  }

  uint16_t ethertype = 0u;
  const uint8_t *payload = NULL;
  size_t payload_len = 0u;

  if (llc[3] == NW_AWDL_OUI_0 && llc[4] == NW_AWDL_OUI_1 && llc[5] == NW_AWDL_OUI_2 &&
      llc[6] == NW_AWDL_ACTION_TYPE && llc[7] == 0x00u) {
    /* Apple AWDL LLC/SNAP + 8 字节 AWDL 数据子头 */
    if (llc_len < NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN) return -1;
    const uint8_t *sub = llc + NW_AWDL_LLC_LEN;
    ethertype = get_be16(sub + 6u);
    payload = sub + NW_AWDL_DATA_SUBHDR_LEN;
    payload_len = llc_len - (NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN);
  } else if (llc[3] == 0x00u && llc[4] == 0x00u && (llc[5] == 0x00u || llc[5] == 0xf8u) &&
             get_be16(llc + 6u) >= 0x0600u) {
    /* 标准 RFC 1042 / 802.1H LLC/SNAP 解封装（例如直传 IPv6 0x86DD） */
    ethertype = get_be16(llc + 6u);
    payload = llc + NW_AWDL_LLC_LEN;
    payload_len = llc_len - NW_AWDL_LLC_LEN;
  } else {
    return -1;
  }

  /* NATIVE_WIFI 模式下硬件 DMA 可能保留 4 B FCS、5 B monitor dot11 偏移或对齐填充（<= 32 B），
   * 导致满 1500 B MTU 报文呈现 1504–1509 B；依据 IPv6/IPv4 头部自带精确载荷长度裁去尾部冗余字节。 */
  if (ethertype == 0x86ddu && payload_len >= 40u && (payload[0] >> 4) == 6u) {
    size_t ip6_total = 40u + (size_t)get_be16(payload + 4u);
    if (ip6_total <= payload_len && (payload_len - ip6_total) <= 32u) {
      payload_len = ip6_total;
    }
  } else if (ethertype == 0x0800u && payload_len >= 20u && (payload[0] >> 4) == 4u) {
    size_t ip4_total = (size_t)get_be16(payload + 2u);
    if (ip4_total >= 20u && ip4_total <= payload_len && (payload_len - ip4_total) <= 32u) {
      payload_len = ip4_total;
    }
  }

  if (payload_len > NW_AWDL_MAX_MTU) return -1;
  size_t eth_total = 14u + payload_len;
  if (eth_total > out_cap) return -1;

  memcpy(out_eth + 0u, da, 6u);
  memcpy(out_eth + 6u, sa, 6u);
  put_be16(out_eth + 12u, ethertype);
  if (payload_len > 0u) {
    memcpy(out_eth + 14u, payload, payload_len);
  }
  *out_len = eth_total;
  return 0;
}

int nw_awdl_data_decap(const uint8_t *dot11_frame, size_t dot11_len,
                       uint8_t *out_eth, size_t out_cap, size_t *out_len) {
  if (!dot11_frame || !out_eth || !out_len) return -1;
  if (dot11_len < NW_IEEE80211_HDR_LEN + NW_AWDL_LLC_LEN) return -1;

  uint16_t fc = get_le16(dot11_frame);
  if ((fc & NW_IEEE80211_FCTL_FTYPE_MASK) != NW_IEEE80211_FCTL_FTYPE_DATA) return -1;
  if ((fc & NW_IEEE80211_FCTL_PROTECTED) != 0u) return -1;
  if ((fc & 0x0300u) != 0u) return -1; /* Require ToDS=0, FromDS=0 */

  size_t hdr_len = NW_IEEE80211_HDR_LEN;
  if ((fc & NW_IEEE80211_STYPE_QOS_DATA) != 0u) {
    hdr_len += 2u;
    if ((fc & NW_IEEE80211_FCTL_ORDER) != 0u) {
      hdr_len += 4u; /* +HTC Control in RAW 802.11n/ac/ax frames */
    }
  }
  if (dot11_len < hdr_len + NW_AWDL_LLC_LEN) return -1;

  /* Addr3 must match fixed AWDL BSSID 00:25:00:FF:94:73 */
  if (memcmp(dot11_frame + 16u, nw_awdl_default_bssid, 6u) != 0) return -1;

  return nw_awdl_llc_payload_to_eth(dot11_frame + 4u, dot11_frame + 10u,
                                    dot11_frame + hdr_len, dot11_len - hdr_len,
                                    out_eth, out_cap, out_len);
}
