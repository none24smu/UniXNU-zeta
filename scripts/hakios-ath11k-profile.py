#!/usr/bin/env python3
"""Make a separate, pinned ath11k source copy for the QCA6490 major-1 port of the mars tree.

The original Linux 7.0.14 source remains untouched. Register/RX definitions are
the audited WCN6855 definitions; CE2 gets the original QCA6490 3200-byte limit.
This is an experimental profile, not a claim of complete silicon equivalence.
"""
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys

# The five files as they are in the Linux 7.0.14 tarball (mk-ath11k.sh pins its sha256). The
# HakiOS build tree's pins had drifted with local experiments there; the port builds the
# pristine tarball and applies the profile in transform() below.
HASHES = {
    'core.c': '89f618dc1986bd1e218b38c4555a4dd19c160c3ad38681dfb9f85324a983266f',
    'core.h': '8e284199835898c9405a904ac25e0b90c946a8748f8e0fb23d19c5e22658e86a',
    'ce.c': '4e97917f2478531f00377d7ecaabed601021284b9c79635a8216651222aa129e',
    'ce.h': 'b46cc3e5f9bce723b8f500a97dd93ddb2d156a8b6a2dded1bdb45b936929ef9d',
    'hw.c': 'b84c11bfa5ec3ea12b6908c30453a9c2b8efc09226c2091d3203ae8ac6a7a1df',
    'mac.c': 'c4f2dba9379546eaafd2e2bd3fccbe9dc61f7aabbc0822e5d7bd8f6a8deee4a9',
    'wmi.c': 'f72ee9bedab80a8bcba7a7375eba83d887c5293e04f08a9d467e5cdbaaf8828c',
    'dp_tx.c': '43a872aa4c4bbe27dee7ab948ea9214f1ab11a490fa43b5de510ee523bf5462e',
    'qmi.c': '3c560fd52bde408aa2f879902bdad973b52aeac588999ef49e54e0b1436e6d67',
}


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError('Pinned source differs: ' + old[:60])
    return text.replace(old, new)


def awdl(mac, wmi):
    """What AirDrop's link (lx_awdl.inc) needs of the driver: a stay on another channel during which everything is received, and
    data frames sent there. Found by Evsio0n's OnePlus 8 port, on the same driver; the command and its answer are laid out as in
    Qualcomm's wlan-fw-api (wmi_unified.h, WMI_OFFCHAN_DATA_TX_SEND_CMDID)."""
    a = mac.index('static int ath11k_mac_op_remain_on_channel(')
    b = mac.index('static ', a + 10)
    stay = replace_once(mac[a:b], '\targ->scan_f_passive = 1;\n',
        '\targ->scan_f_passive = 1;\n'
        '\t/* zeta: frames of strangers too (AWDL has its own network address), and ours may be sent meanwhile */\n'
        '\targ->scan_f_promisc_mode = 1;\n'
        '\targ->scan_f_offchan_mgmt_tx = 1;\n'
        '\targ->scan_f_offchan_data_tx = 1;\n')
    mac = mac[:a] + stay + mac[b:]
    mac = replace_once(mac, '\t} else if (ieee80211_is_mgmt(hdr->frame_control)) {\n\t\tis_prb_rsp',
        '\t} else if (ieee80211_is_mgmt(hdr->frame_control) ||\n'
        '\t\t   (info_flags & IEEE80211_TX_CTL_TX_OFFCHAN)) {\n\t\tis_prb_rsp')
    mac += '''
/* zeta: for lx_awdl.inc */
void ath11k_awdl_flush(struct ieee80211_hw *hw)
{
	struct ath11k *ar = hw->priv;

	flush_work(&ar->wmi_mgmt_tx_work);
}

int ath11k_awdl_pending(struct ieee80211_hw *hw)
{
	struct ath11k *ar = hw->priv;

	return atomic_read(&ar->num_pending_mgmt_tx);
}

/* zeta: for boundary_measure(), where the firmware has no BSS channel information: the same clocks from its general counters.
 * Cycles on the channel, and how many of them it was in use; both go round after some seconds. */
int ath11k_zeta_channel_time(struct ieee80211_hw *hw, u32 *cycles, u32 *busy, int *noise)
{
	struct ath11k *ar = hw->priv;
	struct ath11k_fw_stats_pdev *pdev;
	int ret;

	mutex_lock(&ar->conf_mutex);
	ret = ar->scan.state != ATH11K_SCAN_IDLE ? -EBUSY :
	      ath11k_mac_get_fw_stats(ar, ar->pdev->pdev_id, 0, WMI_REQUEST_PDEV_STAT);
	if (!ret) {
		spin_lock_bh(&ar->data_lock);
		pdev = list_first_entry_or_null(&ar->fw_stats.pdevs, struct ath11k_fw_stats_pdev, list);
		if (pdev) {
			*cycles = pdev->cycle_count;
			*busy = pdev->rx_clear_count;
			*noise = pdev->ch_noise_floor;
		} else {
			ret = -ENODATA;
		}
		spin_unlock_bh(&ar->data_lock);
	}
	mutex_unlock(&ar->conf_mutex);
	return ret;
}
'''
    wmi = replace_once(wmi, 'static u32 ath11k_wmi_mgmt_get_freq(',
        'static unsigned ath11k_awdl_done, ath11k_awdl_failed;\n\nstatic u32 ath11k_wmi_mgmt_get_freq(')
    a = wmi.index('int ath11k_wmi_mgmt_send(')
    b = wmi.index('int ath11k_wmi_vdev_create(', a)
    send = wmi[a:b]
    for old, new in (
        ('\tint ret, len;\n\n', '''	int ret, len;
	const bool data = !ieee80211_is_mgmt(((struct ieee80211_hdr *)frame->data)->frame_control);

	/* zeta: a data frame for the other channel has a command of its own; its rate is ours to say if the firmware has a
	 * traffic class for it that is not paused: 0 dBm (the radio's own limit), OFDM 6 Mbit/s, one stream, four tries, 20 MHz */
	if (data) {
		if (!test_bit(WMI_TLV_SERVICE_OFFCHAN_TX_WMI, ar->ab->wmi_ab.svc_map) &&
		    !test_bit(WMI_TLV_SERVICE_OFFCHAN_DATA_TID_SUPPORT, ar->ab->wmi_ab.svc_map))
			return -EOPNOTSUPP;
		tx_params_valid = test_bit(WMI_TLV_SERVICE_OFFCHAN_DATA_TID_SUPPORT, ar->ab->wmi_ab.svc_map);
	}

'''),
        ('\tif (tx_params_valid)\n\t\tlen +=', '\tif (tx_params_valid || data)\n\t\tlen +='),
        ('FIELD_PREP(WMI_TLV_TAG, WMI_TAG_MGMT_TX_SEND_CMD)',
         'FIELD_PREP(WMI_TLV_TAG, data ? WMI_TAG_OFFCHAN_DATA_TX_SEND_CMD : WMI_TAG_MGMT_TX_SEND_CMD)'),
        ('\tif (tx_params_valid) {\n\t\tparams =', '\tif (tx_params_valid || data) {\n\t\tparams ='),
        ('\t\tparams->tx_params_dword1 |= WMI_TX_PARAMS_DWORD1_CFR_CAPTURE;\n',
         '''		if (data) {
			params->tx_params_dword0 = tx_params_valid ? 0x40101000u : 0;
			params->tx_params_dword1 = tx_params_valid ? 0x00108400u : 0x00100000u;
		} else {
			params->tx_params_dword1 |= WMI_TX_PARAMS_DWORD1_CFR_CAPTURE;
		}
'''),
        ('ath11k_wmi_cmd_send(wmi, skb, WMI_MGMT_TX_SEND_CMDID);',
         'ath11k_wmi_cmd_send(wmi, skb, data ? WMI_OFFCHAN_DATA_TX_SEND_CMDID : WMI_MGMT_TX_SEND_CMDID);'),
    ):
        send = replace_once(send, old, new)
    wmi = wmi[:a] + send + wmi[b:]
    wmi = replace_once(wmi, '\tinfo = IEEE80211_SKB_CB(msdu);\n\tmemset(&info->status, 0, sizeof(info->status));\n',
        '\tinfo = IEEE80211_SKB_CB(msdu);\n'
        '\tif (info->flags & IEEE80211_TX_CTL_TX_OFFCHAN) {\n'
        '\t\tath11k_awdl_done++;\n'
        '\t\tath11k_awdl_failed += tx_compl_param->status != 0;\n'
        '\t}\n'
        '\tmemset(&info->status, 0, sizeof(info->status));\n')
    wmi = replace_once(wmi, 'static struct ath11k *ath11k_get_ar_on_scan_state(', '''/* zeta: the answer to WMI_OFFCHAN_DATA_TX_SEND_CMDID: which frame, how it went, which radio */
static void ath11k_offchan_data_tx_compl_event(struct ath11k_base *ab, struct sk_buff *skb)
{
	struct wmi_mgmt_tx_compl_event param = {};
	const struct wmi_tlv *tlv = (const void *)skb->data;
	const u32 *ev = (const void *)tlv->value;
	struct ath11k *ar;

	if (skb->len < sizeof(*tlv) + 3 * sizeof(u32) ||
	    FIELD_GET(WMI_TLV_TAG, tlv->header) != WMI_TAG_OFFCHAN_DATA_TX_COMPL_EVENT) {
		ath11k_warn(ab, "off-channel data completion: %u bytes, not as expected\\n", skb->len);
		return;
	}
	param.desc_id = ev[0];
	param.status = ev[1];
	param.pdev_id = ev[2];
	rcu_read_lock();
	ar = ath11k_mac_get_ar_by_pdev_id(ab, param.pdev_id);
	if (ar)
		wmi_process_mgmt_tx_comp(ar, &param);
	else
		ath11k_warn(ab, "off-channel data completion for radio %u, which is not there\\n", param.pdev_id);
	rcu_read_unlock();
}

static struct ath11k *ath11k_get_ar_on_scan_state(''')
    wmi = replace_once(wmi, '\tcase WMI_MGMT_TX_COMPLETION_EVENTID:\n',
        '\tcase WMI_OFFCHAN_DATA_TX_COMPLETION_EVENTID:\n\t\tath11k_offchan_data_tx_compl_event(ab, skb);\n\t\tbreak;\n'
        '\tcase WMI_MGMT_TX_COMPLETION_EVENTID:\n')
    wmi += '''
/* zeta: for lx_awdl.inc. What the firmware says it can do, a bit each. */
unsigned ath11k_awdl_services(struct ieee80211_hw *hw)
{
	struct ath11k *ar = hw->priv;
	const unsigned long *map = ar->ab->wmi_ab.svc_map;

	return (test_bit(WMI_TLV_SERVICE_OFFCHAN_TX_WMI, map) ? 1 : 0) |
	       (test_bit(WMI_TLV_SERVICE_OFFCHAN_DATA_TID_SUPPORT, map) ? 2 : 0) |
	       (test_bit(WMI_TLV_SERVICE_RX_PROMISC_ENABLE_SUPPORT, map) ? 4 : 0) |
	       (test_bit(WMI_TLV_SERVICE_NAN, map) ? 8 : 0) |
	       (test_bit(WMI_TLV_SERVICE_NAN_DATA, map) ? 16 : 0);
}

unsigned ath11k_awdl_completions(unsigned *failed)
{
	*failed = ath11k_awdl_failed;
	return ath11k_awdl_done;
}

/* The whole receiver, on every channel (WMI_PDEV_SET_RX_FILTER_PROMISCUOUS_CMDID: header, radio, on or off). */
int ath11k_awdl_receiver(struct ieee80211_hw *hw, int on)
{
	struct ath11k *ar = hw->priv;
	struct {
		u32 tlv_header, pdev_id, enable;
	} *cmd;
	struct sk_buff *skb = ath11k_wmi_alloc_skb(ar->wmi->wmi_ab, sizeof(*cmd));
	int ret;

	if (!skb)
		return -ENOMEM;
	cmd = (void *)skb->data;
	cmd->tlv_header = FIELD_PREP(WMI_TLV_TAG, WMI_TAG_PDEV_SET_RX_FILTER_PROMISCUOUS_CMD) |
			  FIELD_PREP(WMI_TLV_LEN, sizeof(*cmd) - TLV_HDR_SIZE);
	cmd->pdev_id = ar->pdev->pdev_id;
	cmd->enable = on;
	mutex_lock(&ar->conf_mutex);
	ret = ath11k_wmi_cmd_send(ar->wmi, skb, WMI_PDEV_SET_RX_FILTER_PROMISCUOUS_CMDID);
	mutex_unlock(&ar->conf_mutex);
	if (ret)
		dev_kfree_skb(skb);
	return ret;
}
'''
    return mac, wmi


def nan(wmi):
    """Wi-Fi Aware (lx_nan.inc): the firmware runs it itself and is spoken to in messages of its own, carried by one command and one
    event. Laid out as the Duo 2's stock driver does it (qca_cld3_qca6390.ko: send_nan_req_cmd_tlv, extract_nan_event_rsp_tlv): the
    message's length; the message, padded to four bytes; and which bands to leave out or to share, all 0 here."""
    wmi = replace_once(wmi, '/* zeta: for lx_awdl.inc. What the firmware says it can do, a bit each. */\n', '''/* zeta: for lx_nan.inc */
void (*ath11k_zeta_nan_heard)(const void *message, u32 length);

int ath11k_zeta_nan_send(struct ieee80211_hw *hw, const void *message, u32 length)
{
	struct ath11k *ar = hw->priv;
	const u32 padded = round_up(length, 4);
	struct {
		u32 tlv_header, data_len, array;
	} *cmd;
	struct {
		u32 array, tlv_header, disable, share;
	} *config;
	struct sk_buff *skb;
	int ret;

	if (!test_bit(WMI_TLV_SERVICE_NAN, ar->ab->wmi_ab.svc_map))
		return -EOPNOTSUPP;
	if (!length || length > 1500)
		return -EINVAL;
	skb = ath11k_wmi_alloc_skb(ar->wmi->wmi_ab, sizeof(*cmd) + padded + sizeof(*config));
	if (!skb)
		return -ENOMEM;
	cmd = (void *)skb->data;
	cmd->tlv_header = FIELD_PREP(WMI_TLV_TAG, WMI_TAG_NAN_CMD_PARAM) | FIELD_PREP(WMI_TLV_LEN, sizeof(u32));
	cmd->data_len = length;
	cmd->array = FIELD_PREP(WMI_TLV_TAG, WMI_TAG_ARRAY_BYTE) | FIELD_PREP(WMI_TLV_LEN, padded);
	memcpy(cmd + 1, message, length);
	config = (void *)((u8 *)(cmd + 1) + padded);
	config->array = FIELD_PREP(WMI_TLV_TAG, WMI_TAG_ARRAY_STRUCT) | FIELD_PREP(WMI_TLV_LEN, 3 * sizeof(u32));
	config->tlv_header = FIELD_PREP(WMI_TLV_TAG, WMI_TAG_NAN_HOST_CONFIG) | FIELD_PREP(WMI_TLV_LEN, 2 * sizeof(u32));
	mutex_lock(&ar->conf_mutex);
	ret = ath11k_wmi_cmd_send(ar->wmi, skb, WMI_NAN_CMDID);
	mutex_unlock(&ar->conf_mutex);
	if (ret)
		dev_kfree_skb(skb);
	return ret;
}

static void ath11k_zeta_nan_event(struct ath11k_base *ab, struct sk_buff *skb)
{
	const u32 *word = (const void *)skb->data;
	u32 length, room;

	if (skb->len < 3 * sizeof(u32) || FIELD_GET(WMI_TLV_TAG, word[0]) != WMI_TAG_NAN_EVENT_HDR ||
	    FIELD_GET(WMI_TLV_LEN, word[0]) != sizeof(u32) || FIELD_GET(WMI_TLV_TAG, word[2]) != WMI_TAG_ARRAY_BYTE) {
		ath11k_warn(ab, "Wi-Fi Aware event: %u bytes, not as expected\\n", skb->len);
		return;
	}
	length = word[1];
	room = min_t(u32, FIELD_GET(WMI_TLV_LEN, word[2]), skb->len - 3 * sizeof(u32));
	if (length <= room && ath11k_zeta_nan_heard)
		ath11k_zeta_nan_heard(word + 3, length);
}

/* zeta: for lx_awdl.inc. What the firmware says it can do, a bit each. */
''')
    wmi = replace_once(wmi, 'static struct ath11k *ath11k_get_ar_on_scan_state(',
        'static void ath11k_zeta_nan_event(struct ath11k_base *ab, struct sk_buff *skb);\n\n'
        'static struct ath11k *ath11k_get_ar_on_scan_state(')
    return replace_once(wmi, '\tcase WMI_MGMT_TX_COMPLETION_EVENTID:\n',
        '\tcase WMI_NAN_EVENTID:\n\t\tath11k_zeta_nan_event(ab, skb);\n\t\tbreak;\n'
        '\tcase WMI_MGMT_TX_COMPLETION_EVENTID:\n')


def transform(files):
    out = dict(files)
    out['mac.c'], out['wmi.c'] = awdl(files['mac.c'], files['wmi.c'])
    out['wmi.c'] = nan(out['wmi.c'])
    # How often a frame had to be sent: the hardware says so, the driver only keeps it for its debug files. iOS judges the link by it.
    out['dp_tx.c'] = replace_once(files['dp_tx.c'], '\tstatus_rate.try_count = 1;\n',
        '\tstatus_rate.try_count = ts->try_cnt ? ts->try_cnt : 1;\n')
    # Every line the driver prints goes to this tree's console, which is the only way they are seen on the phone.
    out['core.c'] = out['core.c'].replace('unsigned int ath11k_debug_mask;',
        'unsigned int ath11k_debug_mask = 0x8066;   /* mars: ATH11K_DBG_BOOT, the console is the only log */')
    out['core.h'] = out['core.h'].replace('enum ath11k_hw_rev {',
        'enum ath11k_hw_rev {\n\tATH11K_HW_QCA6490_HW10 = 100,\n\t/* Preserve upstream revision values. */')
    out['core.h'] = out['core.h'].replace('\tATH11K_HW_IPQ8074,', '\tATH11K_HW_IPQ8074 = 0,', 1)
    start = files['core.c'].index('\n\t{\n\t\t.name = "wcn6855 hw2.0"')
    end = files['core.c'].index('\n\t},', start) + len('\n\t},')
    profile = files['core.c'][start:end]
    for old, new in (
        ('wcn6855 hw2.0', 'qca6490 hw1.0 (lemonade)'),
        ('ATH11K_HW_WCN6855_HW20', 'ATH11K_HW_QCA6490_HW10'),
        ('WCN6855/hw2.0', 'QCA6490/hw1.0'),
        ('ath11k_host_ce_config_qca6390', 'ath11k_host_ce_config_qca6490'),
        ('ath11k_target_ce_config_wlan_qca6390', 'ath11k_target_ce_config_wlan_qca6490'),
        ('.internal_sleep_clock = true', '.internal_sleep_clock = false'),
        ('.supports_suspend = true', '.supports_suspend = false'),
        ('.global_reset = true', '.global_reset = false'),
    ):
        if old not in profile:
            raise ValueError('Pinned profile field missing: ' + old)
        profile = profile.replace(old, new)
    out['core.c'] = files['core.c'][:start] + profile + files['core.c'][start:]
    # Every line the driver prints goes to this tree's console, which is the only way they are seen on the phone.
    out['core.c'] = out['core.c'].replace('unsigned int ath11k_debug_mask;',
        'unsigned int ath11k_debug_mask = 0x8066;   /* mars: ATH11K_DBG_BOOT, the console is the only log */')
    for name, symbol, field in (
        ('ce.c', 'ath11k_host_ce_config_qca6390', r'(\.src_sz_max = )2048'),
        ('hw.c', 'ath11k_target_ce_config_wlan_qca6390', r'(\.nbytes_max = __cpu_to_le32\()2048'),
    ):
        text = files[name]
        match = re.search(r'const struct \w+ ' + symbol + r'\[\] = \{.*?\n\};', text, re.S)
        if not match:
            raise ValueError('Pinned CE table missing')
        table = match[0].replace(symbol, symbol.replace('qca6390', 'qca6490'))
        a = table.index('/* CE2:'); b = table.index('/* CE3:', a)
        ce2, count = re.subn(field, r'\g<1>3200', table[a:b])
        if count != 1:
            raise ValueError('Unexpected CE2 layout')
        table = table[:a] + ce2 + table[b:]
        if name == 'ce.c':
            for label, following, old, new in (
                ('CE0', 'CE1', '.src_nentries = 16', '.src_nentries = 32'),
                ('CE1', 'CE2', '.dest_nentries = 512', '.dest_nentries = 32'),
                ('CE2', 'CE3', '.dest_nentries = 512', '.dest_nentries = 32'),
                ('CE4', 'CE5', '.src_nentries = 2048', '.src_nentries = 256'),
                ('CE5', 'CE6', '.dest_nentries = 512', '.dest_nentries = 32'),
            ):
                a = table.index('/* ' + label + ':'); b = table.index('/* ' + following + ':', a)
                section, count = re.subn(old, new, table[a:b])
                if count != 1:
                    raise ValueError('Unexpected ' + label + ' layout')
                table = table[:a] + section + table[b:]
            a = table.index('/* CE7:'); b = table.index('/* CE8:', a)
            table = table[:a] + '''/* CE7: host-to-host only on this target */
	{
		.flags = CE_ATTR_FLAGS | CE_ATTR_DIS_INTR,
		.src_nentries = 0,
		.src_sz_max = 0,
		.dest_nentries = 0,
	},

''' + table[b:]
        out[name] = text[:match.end()] + '\n\n' + table + text[match.end():]
    for name, symbol in (('ce.h', 'ath11k_host_ce_config_qca6390'),
                         ('core.h', 'ath11k_target_ce_config_wlan_qca6390')):
        text = out[name]
        declaration = re.search(r'extern const struct \w+ ' + symbol + r'\[\];', text)[0]
        out[name] = text.replace(declaration, declaration + '\n' + declaration.replace('qca6390', 'qca6490'))
    # The radio's two QMI target-memory blocks (6,160,384 bytes type 1 and 3,801,088
    # bytes type 4) are the two windows the kernel mapped for the radio before the
    # driver starts.  dma_alloc_coherent would take them out of the 7 MB rings area
    # and never give them back (the Linux layer does not free), starving the data
    # path's 2 MB link descriptors.  Ask the kernel for the already-mapped windows
    # first, exactly as the vendor stack hands its reserved memory over.
    qmi = out['qmi.c']
    include = '#include <linux/of_irq.h>\n'
    if include not in qmi:
        raise ValueError('Pinned qmi.c include anchor missing')
    qmi = qmi.replace(include,
        include + '\nextern void *hakios_qmi_fw_mem(unsigned index, unsigned size, unsigned long long *address);\n', 1)
    alloc = ('\t\tchunk->vaddr = dma_alloc_coherent(ab->dev,\n'
             '\t\t\t\t\t\t  chunk->size,\n'
             '\t\t\t\t\t\t  &chunk->paddr,\n'
             '\t\t\t\t\t\t  GFP_KERNEL | __GFP_NOWARN);\n')
    if alloc not in qmi:
        raise ValueError('Pinned qmi.c allocation anchor missing')
    qmi = qmi.replace(alloc,
        '\t\t{\n'
        '\t\t\tunsigned long long hakios_addr = 0;\n'
        '\t\t\tvoid *hakios_mem = hakios_qmi_fw_mem(i, chunk->size, &hakios_addr);\n'
        '\t\t\tif (hakios_mem) {\n'
        '\t\t\t\tchunk->vaddr = hakios_mem;\n'
        '\t\t\t\tchunk->paddr = (dma_addr_t)hakios_addr;\n'
        '\t\t\t} else {\n'
        '\t\t\t\tchunk->vaddr = dma_alloc_coherent(ab->dev,\n'
        '\t\t\t\t\t\t\t\t  chunk->size,\n'
        '\t\t\t\t\t\t\t\t  &chunk->paddr,\n'
        '\t\t\t\t\t\t\t\t  GFP_KERNEL | __GFP_NOWARN);\n'
        '\t\t\t}\n'
        '\t\t}\n', 1)
    out['qmi.c'] = qmi
    return out


def main():
    source, output = map(Path, sys.argv[1:])
    if source.resolve() == output.resolve():
        raise SystemExit('A separate output tree is required')
    files = {}
    for name, expected in HASHES.items():
        data = (source / 'ath11k' / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise SystemExit('Source differs from pinned Linux 7.0.14: ' + name)
        files[name] = data.decode()
    stamp = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    if (output / '.hakios-pcie-profile').exists() and (output / '.hakios-pcie-profile').read_text() == stamp:
        return
    shutil.copytree(source, output, dirs_exist_ok=True)
    for name, data in transform(files).items():
        (output / 'ath11k' / name).write_text(data)
    (output / '.hakios-pcie-profile').write_text(stamp)
    (output / '.lemonade-provenance.json').write_text(json.dumps({'linux': '7.0.14', 'inputs': HASHES,
        'profile': 'QCA6490 major 1 (mars)', 'script_sha256': stamp, 'hardware_acceptance': 'separate'}, indent=2) + '\n')


if __name__ == '__main__':
    main()
