/* Part of hakios.wifi_pcie.c: QRTR transport, port table and diagnostic dumps (included in order). */
static int
qrtr_send(struct hakios_qrtr_port *port, uint32_t node, uint32_t to_port, const void *data, size_t length)
{
	hakiospcie_tl("wifi-pcie: QMI send %u bytes to node %u port %#x\n", (unsigned)length, node, to_port);
	hakiospcie_tl("QMI probe: qrtr_send entry %u bytes id %#x caldl %u done %d\n", (unsigned)length, length >= 7 ? ((const uint8_t *)data)[3] : 0u, wifi_cal_download, (int)cal_download_done);
	if (wifi_cal_download && length >= 7 &&
	    ((const uint8_t *)data)[3] == 0x22) {
		static const uint8_t cal[41] = {
			0x00, 0x01, 0x00, 0x27, 0x00, 0x22, 0x00,
			0x01, 0x01, 0x00, 0x01,
			0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x11, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x12, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x13, 0x02, 0x00, 0x00, 0x00,
			0x14, 0x01, 0x00, 0x01 };
		struct qrtr_port *mine0 = (struct qrtr_port *)port;
		cal_download_done = 1;
		hakiospcie_tl("QMI probe: cal download gate passed; mine %p channels %d\n", (void *)mine0, ipcr.channels ? 1 : 0);
		if (mine0 != NULL &&
		    ipcr_qrtr_send(1, mine0->id, node, to_port, cal, sizeof(cal)))
			hakiospcie_tl("QMI probe: the calibration download (%u bytes) went out to node %u port %#x\n", (unsigned)sizeof(cal), node, to_port);
		else {
			cal_download_done = 0;
			hakiospcie_tl("QMI probe: the calibration download did not leave\n");
		}
	}
	struct qrtr_port *mine = (struct qrtr_port *)port;

	if (mine == NULL || qrtr_send_raw == NULL || length == 0 || length > MHI_IPCR_MTU) {
		hakiospcie_tl("wifi-pcie: qrtr_send refused after the re-attach: mine %p raw %p len %u mtu %u\n",
		    (void *)mine, (void *)qrtr_send_raw, (unsigned)length, (unsigned)MHI_IPCR_MTU);
		return -EINVAL;
	}
	if (wifi_tlv_report && length >= 7 &&
	    (((const uint8_t *)data)[3] == 0x23 || ((const uint8_t *)data)[3] == 0x34 ||
	     ((const uint8_t *)data)[3] == 0x2f)) {
		qmi_tlv_report((const uint8_t *)data, (unsigned)length,
		    ((const uint8_t *)data)[3] == 0x23 ? "wlan config" :
		    (((const uint8_t *)data)[3] == 0x34 ? "host cap" : "ini sync"));
	}

	if (wifi_cfg_dumprd && !cfg_dumprd_done && length >= 7 &&
	    ((const uint8_t *)data)[3] == 0x23) {
		const uint8_t *in = (const uint8_t *)data;
		unsigned at = 7, i;

		cfg_dumprd_done = 1;
		while (at + 3 <= (unsigned)length) {
			unsigned tag = in[at], len = in[at + 1] | (in[at + 2] << 8);

			if (at + 3 + len > (unsigned)length) { break; }
			if (tag == 0x13 || tag == 0x14) {
				unsigned n = (len >= 1) ? in[at + 3] : 0;
				hakiospcie_tl("QMI probe: cfg tlv %#x count %u\n", tag, n);
				for (i = 0; i < n && 4 + 4 * i + 3 < len; i++) {
					const uint8_t *e = in + at + 4 + 4 * i;
					hakiospcie_tl("QMI probe: cfg %#x entry %u id %u addr %#x\n",
					    tag, i, e[0] | (e[1] << 8), e[2] | (e[3] << 8));
					if (tag == 0x14 && cfg_rd_count < 48) {
						cfg_rd_pairs[cfg_rd_count++] = (uint16_t)
						    ((e[0] | (e[1] << 8)) << 0);
					}
				}
			}
			at += 3 + len;
		}
	}
	if (wifi_cfg_add13 && !cfg_add13_done && length >= 7 &&
	    ((const uint8_t *)data)[3] == 0x23) {
		/* the vendor's configuration carries a list of nine target registers
		 * (TLV 0x13) that ours has never sent; the firmware may find the WMI
		 * pipe's doorbell through it */
		static const uint32_t targets[9] = {
			0x003c0000u, 0x003c0003u, 0x003c0004u, 0x003c0005u, 0x003c0007u,
			0x00400001u, 0x00400002u, 0x00400007u, 0x00400008u };
		static uint8_t out[1024];
		const uint8_t *in = (const uint8_t *)data;
		unsigned at = 7, used = 7, inserted = 0, i;

		memcpy(out, in, 7);
		while (at + 3 <= (unsigned)length) {
			unsigned tag = in[at], len = in[at + 1] | (in[at + 2] << 8);

			if (at + 3 + len > (unsigned)length) { break; }
			if (!inserted && tag >= 0x14) {
				unsigned k;
				out[used++] = 0x13;
				out[used++] = 37;
				out[used++] = 0;
				out[used++] = 9;
				for (k = 0; k < 9; k++) {
					out[used++] = (uint8_t)(targets[k] & 0xff);
					out[used++] = (uint8_t)((targets[k] >> 8) & 0xff);
					out[used++] = (uint8_t)((targets[k] >> 16) & 0xff);
					out[used++] = (uint8_t)((targets[k] >> 24) & 0xff);
				}
				inserted = 1;
			}
			memcpy(out + used, in + at, 3 + len);
			used += 3 + len;
			at += 3 + len;
		}
		if (!inserted) {
			unsigned k;
			out[used++] = 0x13;
			out[used++] = 37;
			out[used++] = 0;
			out[used++] = 9;
			for (k = 0; k < 9; k++) {
				out[used++] = (uint8_t)(targets[k] & 0xff);
				out[used++] = (uint8_t)((targets[k] >> 8) & 0xff);
				out[used++] = (uint8_t)((targets[k] >> 16) & 0xff);
				out[used++] = (uint8_t)((targets[k] >> 24) & 0xff);
			}
		}
		out[5] = (uint8_t)((used - 7) & 0xff);
		out[6] = (uint8_t)(((used - 7) >> 8) & 0xff);
		cfg_add13_done = 1;
		hakios_qmi_step(26, (int)used);
		hakiospcie_tl("QMI probe: the wlan config with the nine target registers (%u bytes) went out\n",
		    used);
		if (ipcr_qrtr_send(1, mine->id, node, to_port, out, used)) {
			return 0;
		}
		hakiospcie_tl("QMI probe: the config with 0x13 did not leave\n");
	}
	if (wifi_cfg_noshadow && !cfg_noshadow_done && length >= 7 &&
	    ((const uint8_t *)data)[3] == 0x23) {
		/* munch's finding: this firmware takes the configuration WITHOUT a list of
		 * shadow registers (0x13/0x14), and then takes the mode "mission" */
		static uint8_t out[1024];
		const uint8_t *in = (const uint8_t *)data;
		unsigned at = 7, used = 7;

		memcpy(out, in, 7);
		while (at + 3 <= (unsigned)length) {
			unsigned tag = in[at], len = in[at + 1] | (in[at + 2] << 8);
			if (at + 3 + len > (unsigned)length) { break; }
			if (tag == 0x10 || tag == 0x11 || tag == 0x12) {
				memcpy(out + used, in + at, 3 + len);
				used += 3 + len;
			}
			at += 3 + len;
		}
		out[5] = (uint8_t)((used - 7) & 0xff);
		out[6] = (uint8_t)(((used - 7) >> 8) & 0xff);
		cfg_noshadow_done = 1;
		hakios_qmi_step(25, (int)used);
		hakiospcie_tl("QMI probe: the wlan config without shadow registers (%u bytes) went out\n", used);
		if (ipcr_qrtr_send(1, mine->id, node, to_port, out, used)) {
			return 0;
		}
		hakiospcie_tl("QMI probe: the shadow-less wlan config did not leave\n");
	}
	if (wifi_cfg_topaz && !cfg_topaz_done && length >= 7 &&
	    ((const uint8_t *)data)[3] == 0x23) {
		/* topaz's own wlan config: version string, 12 CE pipes, 21 service
		 * entries and 12 shadow-register pairs (571 bytes) */
		static uint8_t out[sizeof(topaz_cfg)];
		memcpy(out, topaz_cfg, sizeof(out));
		out[1] = ((const uint8_t *)data)[1];
		out[2] = ((const uint8_t *)data)[2];
		out[3] = 0x23;
		out[4] = 0x00;
		out[5] = (uint8_t)((sizeof(out) - 7) & 0xff);
		out[6] = (uint8_t)(((sizeof(out) - 7) >> 8) & 0xff);
		cfg_topaz_done = 1;
		hakios_qmi_step(24, (int)sizeof(out));
		hakiospcie_tl("QMI probe: the topaz wlan config (%u bytes, 12 CE pipes) went out\n",
		    (unsigned)sizeof(out));
		if (ipcr_qrtr_send(1, mine->id, node, to_port, out, sizeof(out))) {
			return 0;
		}
		hakiospcie_tl("QMI probe: the topaz wlan config did not leave\n");
	}
	if (wifi_cfg_shadow && !cfg_shadow_done && length >= 7 &&
	    ((const uint8_t *)data)[3] == 0x23) {
		/* our own TLVs (they describe the rings we really allocated), then the
		 * vendor's shadow-register tables verbatim */
		static uint8_t out[1024];
		const uint8_t *in = (const uint8_t *)data;
		unsigned at = 7, used = 7;

		memcpy(out, in, 7);
		while (at + 3 <= (unsigned)length) {
			unsigned tag = in[at], len = in[at + 1] | (in[at + 2] << 8);
			if (at + 3 + len > (unsigned)length) { break; }
			if (tag == 0x10 || tag == 0x11 || tag == 0x12) {
				memcpy(out + used, in + at, 3 + len);
				used += 3 + len;
			}
			at += 3 + len;
		}
		memcpy(out + used, hakios_vendor_shadow, sizeof(hakios_vendor_shadow));
		used += (unsigned)sizeof(hakios_vendor_shadow);
		out[5] = (uint8_t)((used - 7) & 0xff);
		out[6] = (uint8_t)(((used - 7) >> 8) & 0xff);
		cfg_shadow_done = 1;
		hakiospcie_tl("QMI probe: wlan config rebuilt with the vendor's shadow tables (%u bytes)\n", used);
		if (ipcr_qrtr_send(1, mine->id, node, to_port, out, used)) {
			return 0;
		}
		hakiospcie_tl("QMI probe: the rebuilt wlan config did not leave\n");
	}
	if (wifi_cfg_vendor && !cfg_vendor_done && length >= 7 &&
	    ((const uint8_t *)data)[3] == 0x23) {
		/* the vendor's own config, with our transaction id in it */
		static uint8_t cfg[575];
		memcpy(cfg, vendor_wlan_cfg, sizeof(cfg));
		cfg[1] = ((const uint8_t *)data)[1];
		cfg[2] = ((const uint8_t *)data)[2];
		cfg_vendor_done = 1;
		if (ipcr_qrtr_send(1, mine->id, node, to_port, cfg, sizeof(cfg))) {
			hakiospcie_tl("QMI probe: the vendor's wlan config went out (%u bytes)\n",
			    (unsigned)sizeof(cfg));
		} else {
			hakiospcie_tl("QMI probe: the vendor's wlan config did not leave\n");
			cfg_vendor_done = 0;
			return -EIO;
		}
		return 0;
	}
	if (wifi_m3_info && length >= 18 && ((const uint8_t *)data)[3] == 0x3c) {
		/* TLV 0x01 len 8: the address the radio should dump its M3 into */
		uint8_t *edited = (uint8_t *)data;
		if (edited[7] == 0x01 && edited[8] == 0x08 && edited[9] == 0x00) {
			edited[10] = (uint8_t)(wifi_m3_info & 0xff);
			edited[11] = (uint8_t)((wifi_m3_info >> 8) & 0xff);
			edited[12] = (uint8_t)((wifi_m3_info >> 16) & 0xff);
			edited[13] = (uint8_t)((wifi_m3_info >> 24) & 0xff);
			hakiospcie_tl("QMI probe: M3 information points at %#x\n", wifi_m3_info);
		}
	}
	if (length >= 7 && ((const uint8_t *)data)[3] == 0x22) { last_qmi_port = mine->id; }

	if (wifi_mode_raw && mode_raw_done == 0 && length >= 18 && ((const uint8_t *)data)[3] == 0x22
	    && ((const uint8_t *)data)[10] == 0x00) {
		mode_raw_done = 1;
		if (hakios_qmi_mode_send(wifi_mode_raw) == 0)
			hakiospcie_tl("QMI probe: the FTM frame went out before the mission frame\n");
	}

	if (wifi_cal_report && !calrep_done && length >= 7 && ((const uint8_t *)data)[3] == 0x22) {
		static const uint8_t calreq[7] = { 0x00, 0x42, 0x00, 0x26, 0x00, 0x04, 0x00, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
		calrep_done = 1;
		if (ipcr_qrtr_send(1, mine->id, node, to_port, calreq, sizeof(calreq)))
			hakiospcie_tl("QMI probe: the calibration report request went out\n");
		else
			hakiospcie_tl("QMI probe: the calibration report request did not leave\n");
		delay(40000);
	}
	if (wifi_tail && !tail_done && length >= 7 && ((const uint8_t *)data)[3] == 0x3c) {
		/* hakios-tail: the phone's second boot sends these two frames between the m3
		 * information and the ini, and we never have.  Straight out of the
		 * capture, so they are the vendor's own bytes.
		 */
		static const uint8_t tail5c[14] = { 0x00, 0x00, 0x00, 0x5c, 0x00, 0x07, 0x00,
			0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
		static const uint8_t tail33[16] = { 0x00, 0x13, 0x00, 0x33, 0x00, 0x09, 0x00,
			0x10, 0x06, 0x00, 0x8c, 0xaa, 0xce, 0xb0, 0x93, 0x1c };
		tail_done = 1;
		if (ipcr_qrtr_send(1, mine->id, node, to_port, tail5c, sizeof(tail5c)))
			hakiospcie_tl("QMI probe: the vendor's 0x5c frame went out before the ini\n");
		else
			hakiospcie_tl("QMI probe: the 0x5c frame did not leave\n");
		delay(5000);
		if (ipcr_qrtr_send(1, mine->id, node, to_port, tail33, sizeof(tail33)))
			hakiospcie_tl("QMI probe: the vendor's 0x33 mac frame went out before the ini\n");
		else
			hakiospcie_tl("QMI probe: the 0x33 frame did not leave\n");
		delay(5000);
	}
	if (wifi_msa_first && !msa_first_done && length >= 7 && ((const uint8_t *)data)[3] == 0x20) {
		/* the vendor sends nine of these before ind_register, TLV 1 alternating */
		static const uint8_t msa_on[11] = { 0x00, 0x41, 0x00, 0x2e, 0x00, 0x04, 0x00,
			0x01, 0x01, 0x00, 0x01 };
		static const uint8_t msa_off[11] = { 0x00, 0x42, 0x00, 0x2e, 0x00, 0x04, 0x00,
			0x01, 0x01, 0x00, 0x00 };
		msa_first_done = 1;
		for (unsigned n = 0; n < 3; n++) {
			if (ipcr_qrtr_send(1, mine->id, node, to_port,
			    (n & 1) ? msa_off : msa_on, sizeof(msa_on)))
				hakiospcie_tl("QMI probe: MSA ready %u went out before ind_register\n", n);
			else
				hakiospcie_tl("QMI probe: MSA ready %u did not leave\n", n);
			delay(20000);
		}
	}
	if (wifi_msa_info && !msa_info_done && length >= 7 && ((const uint8_t *)data)[3] == 0x22) {
		/* the vendor's own MSA info request, captured from its stack */
		static const uint8_t info[25] = { 0x00, 0x43, 0x00, 0x2d, 0x00, 0x12, 0x00,
			0x01, 0x08, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
			0x10, 0x04, 0x00, 0xff, 0xff, 0xff, 0x7f };
		msa_info_done = 1;
		if (ipcr_qrtr_send(1, mine->id, node, to_port, info, sizeof(info)))
			hakiospcie_tl("QMI probe: the MSA info request went out before the mode request\n");
		else
			hakiospcie_tl("QMI probe: the MSA info request did not leave\n");
		delay(30000);
	}
	if (wifi_msa_ready && !msa_done && length >= 7 && ((const uint8_t *)data)[3] == 0x22) {
		static const uint8_t msa[11] = { 0x00, 0x41, 0x00, 0x2e, 0x00, 0x04, 0x00,
			0x01, 0x01, 0x00, 0x01 };
		msa_done = 1;
		if (ipcr_qrtr_send(1, mine->id, node, to_port, msa, sizeof(msa)))
			hakiospcie_tl("QMI probe: the MSA ready went out before the mode request\n");
		else
			hakiospcie_tl("QMI probe: the MSA ready did not leave\n");
		delay(20000);
	}
	if (length >= 7 && length <= sizeof(hakios_rm_frame) &&
	    ((const uint8_t *)data)[3] == 0x36) {
		memcpy(hakios_rm_frame, data, length);
		hakios_rm_len = length;
	}
	if (wifi_mac && !mac_done && length >= 7 && ((const uint8_t *)data)[3] == 0x2f) {
		static const uint8_t mac[16] = { 0x00, 0x40, 0x00, 0x33, 0x00, 0x09, 0x00,
			0x10, 0x06, 0x00, 0x8c, 0xaa, 0xce, 0xb0, 0x93, 0x1c };
		mac_done = 1;
		if (ipcr_qrtr_send(1, mine->id, node, to_port, mac, sizeof(mac))) {
			hakiospcie_tl("QMI probe: the mac address request went out before the ini\n");
		} else {
			hakiospcie_tl("QMI probe: the mac address request did not leave\n");
		}
		delay(20000);
	}
	if (length >= 18 && ((const uint8_t *)data)[3] == 0x25) {
		uint8_t *edited = (uint8_t *)data;
		if (length >= 24) {
			const uint8_t *t = edited + length - 24;
			hakiospcie_tl("QMI probe: board tail %u:%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
			    (unsigned)length, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7],
			    t[8], t[9], t[10], t[11], t[12], t[13], t[14], t[15],
			    t[16], t[17], t[18], t[19], t[20], t[21], t[22], t[23]);
		if (wifi_pings && !pings_done) {
			uint8_t ping[7] = { 0x00, 0x41, 0x00, 0x24, 0x00, 0x00, 0x00 };
			pings_done = 1;
			for (unsigned p = 0; p < wifi_pings; p++) {
				ping[1] = (uint8_t)(0x41u + p);
				if (!ipcr_qrtr_send(1, mine->id, node, to_port, ping, sizeof(ping))) {
					hakiospcie_tl("QMI probe: empty capability %u did not leave\n", p);
					break;
				}
				delay(20000);
			}
			hakiospcie_tl("QMI probe: %u empty capability requests sent before the board data\n", wifi_pings);
		}
		}
		if (wifi_qdss && !qdss_asked) { qmi_qdss_ask(node, to_port); }
		if (!board_file_id_keep) { qmi_board_file_id_zero(edited, (unsigned)length); }
		qmi_board_type_claim(edited, (unsigned)length);
		if (wifi_board_strip) {
			unsigned was = (unsigned)length;
			length = qmi_board_strip(edited, was);
			hakiospcie_tl("QMI probe: board frame stripped %u -> %u bytes\n", was, (unsigned)length);
		}
		/* The radio stops answering partway through the board file. Give it
		 * a moment between pieces: the copy is done by its own firmware, and
		 * a burst of six kilobyte messages may be more than it can take. */
		if (wifi_board_pace != 0 && edited[15] != 0x04) {
			unsigned seg = 0, total = 0;
			for (unsigned i = 7; i + 7 <= length; i++) {
				if (edited[i] == 0x11 && edited[i + 1] == 0x04 && edited[i + 2] == 0x00) {
					total = (unsigned)edited[i + 3] | ((unsigned)edited[i + 4] << 8) |
					    ((unsigned)edited[i + 5] << 16) | ((unsigned)edited[i + 6] << 24);
				}
				if (edited[i] == 0x12 && edited[i + 1] == 0x04 && edited[i + 2] == 0x00) {
					seg = (unsigned)edited[i + 3];
				}
			}
			if (board_file_total == 0) {
				board_file_total = total;
			} else if (board_total_constant && total != board_file_total) {
				for (unsigned i = 7; i + 7 <= length; i++) {
					if (edited[i] == 0x11 && edited[i + 1] == 0x04 &&
					    edited[i + 2] == 0x00) {
						edited[i + 3] = (uint8_t)(board_file_total & 0xff);
						edited[i + 4] = (uint8_t)((board_file_total >> 8) & 0xff);
						edited[i + 5] = (uint8_t)((board_file_total >> 16) & 0xff);
						edited[i + 6] = (uint8_t)((board_file_total >> 24) & 0xff);
						total = board_file_total;
						break;
					}
				}
			}
			hakiospcie_tl("QMI probe: board piece %u, total %u (%u left), %u ms apart\n",
			    seg, total, total, wifi_board_pace);
			if (board_repeat_first) {
				for (unsigned i = 7; i + 7 <= length; i++) {
					if (edited[i] == 0x12 && edited[i + 1] == 0x04 &&
					    edited[i + 2] == 0x00) {
						edited[i + 3] = 0; edited[i + 4] = 0;
						edited[i + 5] = 0; edited[i + 6] = 0;
						break;
					}
				}
				seg = 0;  /* the wire says segment zero; say so here too */
			}
			if (wifi_board_end && seg == 3) {
				for (unsigned i = length >= 8 ? length - 8 : 7; i + 7 <= length; i++) {
					if (edited[i] == 0x14 && edited[i + 1] == 0x01 &&
					    edited[i + 2] == 0x00) {
						edited[i + 3] = 1;
						hakiospcie_tl("QMI probe: calling piece %u the last one\n", seg);
						break;
					}
				}
			}
			{
				unsigned wire = 0;
				for (unsigned i = 7; i + 7 <= length; i++) {
					if (edited[i] == 0x12 && edited[i + 1] == 0x04 &&
					    edited[i + 2] == 0x00) { wire = (unsigned)edited[i + 3]; break; }
				}
				hakiospcie_tl("QMI probe: wire piece %u\n", wire);
			}
			delay(wifi_board_pace * 1000);
		}
	}
	/* wifi_mem_empty: hand the radio an empty respond-mem, the way Linux'
	 * delayed path does, to see whether it is the payload that silences it. */
	if (wifi_mem_empty && length >= 7 && ((const uint8_t *)data)[0] == 0 &&
	    ((const uint8_t *)data)[3] == 0x36 && ((const uint8_t *)data)[4] == 0) {
		uint8_t empty[7];
		memcpy(empty, data, 5);
		empty[5] = 0; empty[6] = 0;
		hakiospcie_tl("QMI probe: answering the memory request with an empty reply, not %u bytes\n", (unsigned)length);
		data = empty; length = sizeof(empty);
	} else if (wifi_mem_shift && length >= 27 && ((const uint8_t *)data)[3] == 0x36 && ((const uint8_t *)data)[4] == 0) {
		/* The size of each segment comes out eight bits too high: 0x01005e00
		 * where the radio asked for 0x0001005e. Find each segment by its
		 * address and divide the size that follows it back down. */
		/* From the dump: each segment is eight bytes of address, one pad
		 * byte, four bytes of size, then four bytes of type. */
		uint8_t *editable = (uint8_t *)data;
		for (unsigned at = 7; at + 17 <= length; at++) {
			uint64_t address = 0;
			memcpy(&address, editable + at, sizeof(address));
			if (address < WIFI_ALLOC_IOVA || address >= WIFI_DATA_LIMIT) { continue; }
			uint32_t size = 0;
			memcpy(&size, editable + at + 9, sizeof(size));
			uint32_t fixed = size >> 8;
			if ((size & 0xff) || fixed < 1024 || fixed > 8u * 1024 * 1024) { continue; }
				memcpy(editable + at + 9, &fixed, sizeof(fixed));
			hakiospcie_tl("QMI probe: segment at %#llx says %u bytes, corrected to %u\n",
			    address, size, fixed);
			if (wifi_mem_type) {
				uint32_t wanted = wifi_mem_type;
				memcpy(editable + at + 13, &wanted, sizeof(wanted));
				hakiospcie_tl("QMI probe: its type is now %u, not the zero that was there\n",
				    wifi_mem_type);
			}
			if (wifi_mem_align) {
				uint64_t mask = (uint64_t)wifi_mem_align - 1;
				uint64_t rounded = address & ~mask;
				if (rounded != address) {
					memcpy(editable + at, &rounded, sizeof(rounded));
					hakiospcie_tl("QMI probe: that segment moved from %#llx to %#llx\n",
					    address, rounded);
				}
			}
		}
		for (unsigned at = 0; at < length; at += 8) {
			char line[80];
			int used = 0;
			used += snprintf(line + used, sizeof(line) - used, "QMI probe: final +%u:", at);
			for (unsigned b = at; b < length && b < at + 8; b++) {
				used += snprintf(line + used, sizeof(line) - used, " %02x", ((const uint8_t *)data)[b]);
			}
			hakiospcie_tl("%s\n", line);
		}
	} else if (wifi_mem_real != 6 && ipcr.memory_count && length >= 7 && ((const uint8_t *)data)[3] == 0x36 &&
	    ((const uint8_t *)data)[4] == 0) {
		/*
		 * Answer from our own reading of the request, not from ath11k's decode of it:
		 * the radio wants each segment handed back with the type and size it asked for
		 * (Linux echoes type verbatim, qmi.c:1900), and ath11k's decoder reads those
		 * fields one byte off. addr, size, type, restore: seventeen bytes a segment.
		 */
		static uint8_t answered[11 + 17 * 16];
		static uint64_t seg_iova[16];
		static uint32_t seg_size[16];
		hakiospcie_tl("QMI probe: answering from our own table, %u segments\n", ipcr.memory_count);
		unsigned count = ipcr.memory_count > 16 ? 16 : ipcr.memory_count;
		unsigned at = 11;

		/* the QMI header stays what ath11k wrote: type, transaction, message */
		memcpy(answered, data, 7);
		answered[7] = 0x01;
		/* mem_seg_len is ONE byte on the wire: the vendor's 45-byte reply has
		 * "01 23 00" then "02", and its first record starts at offset 11. */
		answered[10] = (uint8_t)(count & 0xff);
		for (unsigned i = 0; i < count; i++) {
			uint32_t size = ipcr.memory[i].size;
			uint32_t type = ipcr.memory[i].type;
			uint64_t addr = 0;

			/* real host memory, published in the card's own stage one table: the
			 * radio writes the board data and the calibration straight into it */
			if (wifi_mem_real != 2 && mem_host_ready && i < 2 && mem_host_iova[i]) {
				addr = mem_host_iova[i];
			} else if (wifi_mem_real != 1) {
				addr = 0xa3000000ull + (uint64_t)i * 0x2000000ull;
			} else if (seg_iova[i] && seg_size[i] >= size) {
				addr = seg_iova[i];
			} else if (size && size <= 64u * 1024 * 1024) {
				vm_offset_t memory = 0;
				uint64_t fresh = 0;
				if (dma_allocate(size, true, &memory, &fresh)) {
					seg_iova[i] = fresh;
					seg_size[i] = size;
					addr = fresh;
					hakiospcie_tl("QMI probe: %u bytes of host memory for type %u at %#llx\n",
					    size, type, addr);
				}
			}
			if (!addr) {
				addr = 0xa3000000ull + (uint64_t)i * 0x2000000ull;
				hakiospcie_tl("QMI probe: no host memory for type %u, falling back to %#llx\n",
				    type, addr);
			}

			if (i == 0 && wifi_seg0) { addr = wifi_seg0; }
			if (i == 1 && wifi_seg1) { addr = wifi_seg1; }
			memcpy(answered + at, &addr, 8);
			memcpy(answered + at + 8, &size, 4);
			memcpy(answered + at + 12, &type, 4);
			answered[at + 16] = 0x00;
			hakiospcie_tl("QMI probe: echoing type %u, %u bytes at %#llx\n", type, size, addr);
			at += 17;
		}
		{
			unsigned body = at - 7;
			unsigned tlv = body - 3;
			/* both lengths follow from at, which now starts at 14 */

			answered[5] = (uint8_t)(body & 0xff);
			answered[6] = (uint8_t)((body >> 8) & 0xff);
			answered[8] = (uint8_t)(tlv & 0xff);
			answered[9] = (uint8_t)((tlv >> 8) & 0xff);
		}
		data = answered;
		length = at;
		hakiospcie_tl("QMI probe: answering from the request itself: %u bytes, %u segments\n", at, count);
	} else if (length >= 7 && ((const uint8_t *)data)[3] == 0x4c) {
		hakiospcie_tl("QMI probe: device info out, %u bytes\n", length);
	} else if (length >= 12 && ((const uint8_t *)data)[3] == 0x25) {
		/* the board file download: one segment at a time, and the radio answers each */
		const uint8_t *b = (const uint8_t *)data;
		unsigned at;
		hakiospcie_tl("QMI probe: 0x25 out, %u bytes\n", length);
		for (at = 0; at + 8 <= 32 && at < length; at += 8)
			hakiospcie_tl("QMI probe: 0x25 %02u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    at, b[at], b[at+1], b[at+2], b[at+3], b[at+4], b[at+5], b[at+6], b[at+7]);
		if (length >= 16) {
			at = length - 16;
			hakiospcie_tl("QMI probe: 0x25 tail %u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    at, b[at], b[at+1], b[at+2], b[at+3], b[at+4], b[at+5], b[at+6], b[at+7]);
			hakiospcie_tl("QMI probe: 0x25 tail %u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    at + 8, b[at+8], b[at+9], b[at+10], b[at+11], b[at+12], b[at+13], b[at+14], b[at+15]);
		}
	} else if (wifi_mem_build && length >= 7 && ((const uint8_t *)data)[3] == 0x36 && ((const uint8_t *)data)[4] == 0) {
		/* The two regions are inside the 45 MB window dma_prepare() mapped; the
		 * firmware windows stay below the CE rings and skb slots, and page aligned. */
		uint8_t built[47];
		uint64_t first = 0xa3000000ull, second = 0xa3200000ull;
		uint32_t first_size = 65530, second_size = 262202, zero = 0;
		unsigned found = 0;
		for (unsigned at = 7; at + 8 <= length && found < 2; at++) {
			uint64_t value = 0;
			memcpy(&value, (const uint8_t *)data + at, sizeof(value));
			if (value < WIFI_ALLOC_IOVA || value >= WIFI_DATA_LIMIT || (value & 4095)) { continue; }
			if (found == 0) { first = value; } else { second = value; }
			found++;
		}
		memcpy(built, data, 5);
		built[5] = 0x28; built[6] = 0x00;
		built[7] = 0x01; built[8] = 0x25; built[9] = 0x00;
		built[10] = 0x02;
		memcpy(built + 11, &first, 8);
		built[19] = 0x00;
		memcpy(built + 20, &first_size, 4);
		memcpy(built + 24, &zero, 4);
		built[28] = 0x00;
		memcpy(built + 29, &second, 8);
		built[37] = 0x00;
		memcpy(built + 38, &second_size, 4);
		memcpy(built + 42, &zero, 4);
		built[46] = 0x00;
		hakiospcie_tl("QMI probe: composing a 47 byte reply, eighteen bytes a segment: %#llx/%u and %#llx/%u\n",
		    first, first_size, second, second_size);
		data = built;
		length = sizeof(built);
	} else if (wifi_mem_align && length >= 12 && ((const uint8_t *)data)[3] == 0x36 && ((const uint8_t *)data)[4] == 0) {
		uint8_t *editable = (uint8_t *)data;
		uint64_t mask = (uint64_t)wifi_mem_align - 1;
		for (unsigned at = 7; at + 8 <= length; at++) {
			uint64_t value = 0;
			memcpy(&value, editable + at, sizeof(value));
			if (value < WIFI_ALLOC_IOVA || value >= WIFI_DATA_LIMIT || (value & mask) == 0) { continue; }
			uint64_t fixed = value & ~mask;
			memcpy(editable + at, &fixed, sizeof(fixed));
			hakiospcie_tl("QMI probe: segment address %#llx aligned down to %#llx\n",
			    value, fixed);
		}
	} else if (length >= 12 && ((const uint8_t *)data)[3] == 0x36 && ((const uint8_t *)data)[4] == 0) {
		const uint8_t *body = (const uint8_t *)data + 7;
		unsigned reported = body[0];
		hakiospcie_tl("QMI probe: the reply carries %u segments\n", reported);
		for (unsigned i = 0; i < reported && i < 4; i++) {
			uint64_t addr = 0; uint32_t size = 0, type = 0;
			memcpy(&addr, body + 1 + i * 17, sizeof(addr));
			memcpy(&size, body + 9 + i * 17, sizeof(size));
			memcpy(&type, body + 13 + i * 17, sizeof(type));
			hakiospcie_tl("QMI probe: segment %u: %#llx for %u bytes, type %u\n", i, addr, size, type);
		}
	}
	{
		/*
		 * The last piece of a file has to carry end = 1, or the radio keeps
		 * waiting for more pieces and never looks at what follows.  Our QMI
		 * encoder writes that byte as zero, so set it here: a piece whose
		 * total_size is no larger than one piece is the last one.
		 */
		uint8_t *b = (uint8_t *)(uintptr_t)data;

		if (length >= 24 && b[3] == 0x25) {
			/* total_size is the fourth TLV, at a fixed place in this message */
			unsigned at, total = 0xffffffffu, end_at = 0;

			for (at = 7; at + 7 <= 40 && at + 7 <= (unsigned)length; at++) {
				if (b[at] == 0x11 && b[at + 1] == 0x04 && b[at + 2] == 0x00) {
					total = b[at + 3] | (b[at + 4] << 8) | ((unsigned)b[at + 5] << 16) | ((unsigned)b[at + 6] << 24);
					break;
				}
			}
			/* end and bdf_type are the last eight bytes: end, then bdf type */
			if (b[length - 8] == 0x14 && b[length - 7] == 0x01 && b[length - 6] == 0x00) {
				end_at = (unsigned)length - 5;
			}
			if (end_at != 0 && total <= 6144 && b[end_at] != 1) {
				b[end_at] = 1;
				hakiospcie_tl("QMI probe: last piece of %u bytes: end set to 1\n", total);
			}
		}
	}
	/* HAKIOS: the vendor's host takes 168 ms to build this reply; the firmware may need that
	 * time to arm its response handler, and refuse an answer that arrives in microseconds. */
	if (wifi_mem_wait && length >= 7 && ((const uint8_t *)data)[3] == 0x36 && ((const uint8_t *)data)[4] == 0) {
		hakiospcie_tl("QMI probe: holding the memory reply %u us before it leaves\n", wifi_mem_wait);
		delay(wifi_mem_wait);
	}
	if (wifi_qrtr_resume) {
		/* HAKIOS: the radio stops sending after a fixed number of frames. QRTR refills
		 * its send credit with a RESUME_TX; hand one back with every reply we send. */
		struct hakiospcie_qrtr_control grant = {7, {node, to_port, 0, 0}};

		if (!ipcr_qrtr_send(7, mine->id, node, to_port, &grant, sizeof(grant))) {
			hakiospcie_tl("QMI probe: the credit grant did not go out\n");
		} else {
			hakiospcie_tl("QMI probe: credit granted to node %u port %#x from port %#x\n",
			    node, to_port, mine->id);
		}
	}
	bool sent = ipcr_qrtr_send(1, mine->id, node, to_port, data, (unsigned)length);
	if (sent && length >= 7 && ((const uint8_t *)data)[3] == 0x20) {
		daemon_start(node, to_port);
	}
	return sent ? 0 : -EIO;
}

/* what the radio has already told us about, so a lookup can be answered from memory */
struct qrtr_known {
	uint32_t service, version, instance, node, port;
	struct qrtr_known *next;
};

static struct qrtr_known *qrtr_known;

static void
qrtr_remember(bool found, uint32_t service, uint32_t version, uint32_t instance, uint32_t node, uint32_t port)
{
	struct qrtr_known *known = qrtr_known, **at = &qrtr_known;

	while (known != NULL) {
		if (known->service == service && known->version == version && known->instance == instance) {
			break;
		}
		known = known->next;
	}
	if (!found) {
		if (known != NULL) {
			*at = known->next;
			kfree_type(struct qrtr_known, known);
		}
		return;
	}
	if (known == NULL) {
		known = kalloc_type(struct qrtr_known, Z_WAITOK | Z_ZERO);
		if (known == NULL) {
			return;
		}
		known->service = service; known->version = version; known->instance = instance;
		known->next = qrtr_known; qrtr_known = known;
	}
	known->node = node; known->port = port;
}

static int
qrtr_lookup(struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	struct qrtr_port *mine = (struct qrtr_port *)port;
	struct qrtr_lookup *ask;
	/* QRTR_TYPE_NEW_LOOKUP is 8, its body (service, version, instance); the router answers with NEW_SERVER. */
	struct hakiospcie_qrtr_control control = {0};

	if (mine == NULL) {
		return -EINVAL;
	}
	for (ask = mine->lookups; ask != NULL; ask = ask->next) {
		if (ask->service == service && ask->version == version && ask->instance == instance) {
			break;
		}
	}
	if (ask == NULL) {
		ask = kalloc_type(struct qrtr_lookup, Z_WAITOK | Z_ZERO);
		if (ask == NULL) {
			return -ENOMEM;
		}
		ask->service = service; ask->version = version; ask->instance = instance;
		ask->next = mine->lookups; mine->lookups = ask;
	}
	for (struct qrtr_known *known = qrtr_known; known != NULL; known = known->next) {
		if (known->service != service ||
		    (version != 0xffffffffu && known->version != version) ||
		    (instance != 0xffffffffu && known->instance != instance)) {
			continue;
		}
		hakiospcie_tl("wifi-pcie: service %#x version %u instance %u is already known: node %u port %#x\n",
		    service, version, instance, known->node, known->port);
		if (((struct qrtr_port *)port)->server != NULL) {
			((struct qrtr_port *)port)->server(((struct qrtr_port *)port)->context, true, service, version, instance, known->node, known->port);
		}
		return 0;
	}
	control.command = 8;
	control.words[0] = service;
	control.words[1] = version;
	control.words[2] = instance;
	if (!ipcr_qrtr_send(8, mine->id, 0xffffffffu, QRTR_CONTROL_PORT, &control, sizeof(control))) {
		return -EIO;
	}
	hakiospcie_tl("wifi-pcie: asked the router where service %#x version %u instance %u is\n",
	    service, version, instance);
	return 0;
}

static void
qrtr_close(struct hakios_qrtr_port *port)
{
	struct qrtr_port *mine = (struct qrtr_port *)port, **at = &qrtr_ports;

	if (mine == NULL) {
		return;
	}
	while (mine->lookups != NULL) {
		struct qrtr_lookup *ask = mine->lookups;

		mine->lookups = ask->next;
		kfree_type(struct qrtr_lookup, ask);
	}
	while (*at != NULL && *at != mine) {
		at = &(*at)->next;
	}
	if (*at == mine) {
		*at = mine->next;
	}
	kfree_type(struct qrtr_port, mine);
}

static const struct hakios_qrtr_ops qrtr_ops = {
	.open = qrtr_open,
	.send = qrtr_send,
	.lookup = qrtr_lookup,
	.close = qrtr_close,
};

bool
hakios_qrtr_attach(int (*send)(const void *, unsigned))
{
	qrtr_send_raw = send;
	qrtr_send_saved = send;
	hakios_qmi_set_transport(&qrtr_ops);
	hakiospcie_tl("wifi-pcie: the QRTR router is up (one node of our own, ports 0x%x and up)\n", qrtr_next_port);
	return true;
}

/* One whole QRTR packet, as it came off the IPCR channel. */
void
hakios_qrtr_deliver(const void *packet, unsigned length)
{
	struct hakiospcie_qrtr_header header = {0};
	const uint8_t *data = (const uint8_t *)packet;
	unsigned offset;

	if (length < sizeof(header) || data[0] != 1) {
		return;
	}
	memcpy(&header, data, sizeof(header));
	offset = sizeof(header);
	if (offset > length || header.size > length - offset) {
		return;
	}
	if (header.dest_port != QRTR_CONTROL_PORT) {
		hakiospcie_tl("wifi-pcie: QMI receive %u bytes for port %#x from node %u port %#x\n",
		    header.size, header.dest_port, header.source_node, header.source_port);
	}
	if (header.dest_port == QRTR_CONTROL_PORT && header.size >= 8) {
		/* NEW_SERVER (4) and DEL_SERVER (5): (service, instance << 8 | version, node, port). */
		struct hakiospcie_qrtr_control control = {0};

		memcpy(&control, data + offset, header.size < sizeof(control) ? header.size : sizeof(control));
		if (control.command == 4 || control.command == 5) {
			uint32_t service = control.words[0];
			uint32_t version = control.words[1] & 255;
			uint32_t instance = control.words[1] >> 8;

			qrtr_remember(control.command == 4, service, version, instance, control.words[2], control.words[3]);
			hakiospcie_tl("wifi-pcie: the router says service %#x version %u instance %u is %s (node %u port %#x)\n",
			    service, version, instance, control.command == 4 ? "there" : "gone",
			    control.words[2], control.words[3]);
			for (struct qrtr_port *port = qrtr_ports; port != NULL; port = port->next) {
				if (port->server == NULL) {
					continue;
				}
				for (struct qrtr_lookup *ask = port->lookups; ask != NULL; ask = ask->next) {
					if (ask->service != service ||
					    (ask->version != 0xffffffffu && ask->version != version) ||
					    (ask->instance != 0xffffffffu && ask->instance != instance)) {
						continue;
					}
					port->server(port->context, control.command == 4, service, version, instance,
					    control.words[2], control.words[3]);
				}
			}
		}
		return;
	}
	for (struct qrtr_port *port = qrtr_ports; port != NULL; port = port->next) {
		if (port->id == header.dest_port && port->receive != NULL) {
			port->receive(port->context, header.source_node, header.source_port, data + offset, header.size);
			return;
		}
	}
}

void
hakios_qrtr_poll(void)
{
}

void
hakios_qrtr_detach(void)
{
	if (qrtr_keep_ports) {
		/* A cold re-attach is coming: keep the ports (the QMI session holds
		 * one) and only drop the transport. */
		qrtr_send_raw = NULL;
		hakios_qmi_set_transport(NULL);
		hakiospcie_tl("wifi-pcie: the QRTR ports are kept for the second boot\n");
		return;
	}
	while (qrtr_ports != NULL) {
		qrtr_close((struct hakios_qrtr_port *)qrtr_ports);
	}
	qrtr_send_raw = NULL;
	hakios_qmi_set_transport(NULL);
}

int
hakiospcie_lx_os_thread(const char *name, void (*function)(void *), void *argument)
{
	thread_t thread;

	if (kernel_thread_start((thread_continue_t)function, argument, &thread) != KERN_SUCCESS) {
		return EAGAIN;
	}
	thread_set_thread_name(thread, name);
	thread_deallocate(thread);
	return 0;
}

void
hakiospcie_lx_os_wakeup(const void *address)
{
	wakeup((event_t)address);
}

/*
 * The object built by tools/mk-ath11k.sh has these: lx_start() brings the radio up (it is the entry point the
 * Linux driver's probe ends in), lx_stop() puts it down. This is what the stages call.
 */
extern int lx_start(void);
extern void lx_stop(void);

int
hakios_lx_start(void)
{
	int result = lx_start();

	hakiospcie_tl("wifi-pcie: the ath11k object returned %d\n", result);
	return result;
}

void
hakios_lx_stop(void)
{
	lx_stop();
}

/* The radio's MHI execution environment, for readers outside this file: 0x2 is mission mode, 0x3 is the
   system error the firmware raises when it gives up, and any other value names where it stopped. */
/* Walk what the radio owns and print runs that look like source references.  The memory is
   46 MB of firmware heap; a byte loop was still running when the stage gave up, so the test
   is done a 32-bit word at a time (word scan: four printable bytes, then read the run). */
static void
scan_radio_words(unsigned limit)
{
    unsigned printed = 0, scanned = 0;

    hakiospcie_tl("QMI probe: searching what the radio owns: %u allocations\n", dma_space.allocation_count);
    for (unsigned a = 0; a < dma_space.allocation_count && printed < limit; a++) {
        const unsigned char *p = (const unsigned char *)(dma_space.allocations[a].cached != 0 ?
            dma_space.allocations[a].cached : dma_space.allocations[a].uncached);
        unsigned size = dma_space.allocations[a].size;
        unsigned words;

        if (p == NULL || size == 0 || (uintptr_t)p < 0x1000) {
            continue;
        }
        words = size / 4;
        scanned += size;
        for (unsigned i = 0; i + 1 < words && printed < limit; i++) {
            uint32_t v = ((const uint32_t *)p)[i];
            unsigned run = 0, has_dotc = 0, digits = 0;

            if (v & 0x80808080u) {
                continue;               /* high bit set in some byte: not text */
            }
            for (unsigned k = 0; k < 4; k++) {
                unsigned char c = (unsigned char)(v >> (8 * k));
                if (c < 0x20 || c > 0x7e) {
                    break;
                }
                run++;
            }
            if (run != 4) {
                continue;
            }
            /* Four printable bytes: extend to the end of the run and judge it. */
            {
                unsigned start = i * 4, n = 4;
                while (start + n < size && n < 96) {
                    unsigned char c = p[start + n];
                    if (c < 0x20 || c > 0x7e) {
                        break;
                    }
                    n++;
                }
                for (unsigned j = 0; j < n; j++) {
                    unsigned char c = p[start + j];
                    if (c == '.') {
                        has_dotc = 1;
                    }
                    if (c >= '0' && c <= '9') {
                        digits = 1;
                    }
                }
                if (n >= 8 && has_dotc && digits) {
                    char text[97];
                    for (unsigned j = 0; j < n; j++) {
                        text[j] = (char)p[start + j];
                    }
                    text[n] = '\0';
                    hakiospcie_tl("QMI probe: the radio says [%#x]: %s\n", start, text);
                    printed++;
                }
            }
        }
    }
    hakiospcie_tl("QMI probe: the radio's own words: %u lines out of %u bytes\n", printed, scanned);
}

void
hakiospcie_wifi_dump_fault(const char *why)
{
	if (rd(bar, 0x128) == 3) { hakiospcie_wifi_rddm_dump(); }
	if ((rd(bar, 0x128) & 0x3fu) == 3u) {
		static uint64_t crashes;
		extern void centauri_wlan_crashed(const char *, uint64_t) __attribute__((weak_import));   /* bt/Centauri.cpp: wifid hears of it */
		if (&centauri_wlan_crashed != NULL) { centauri_wlan_crashed("WLAN", ++crashes); }
	}
	scan_pool_text(why);
    if (!dma_space.owned) {
        return;
    }
    uint32_t fsr = rd(dma_space.cb, 0x58);
    uint64_t far = rd64(dma_space.cb + 0x60);
    uint32_t sctlr = rd(dma_space.cb, 0x00), ttbr0 = rd(dma_space.cb, 0x20);
    uint32_t global = rd(dma_space.mmio, 0x48);
    uint32_t sid = rd(dma_space.mmio, 0x1400 + 4 * dma_space.context) & 0xffff;
    hakiospcie_tl("QMI probe: fault %s: EE %#x MHISTATUS %#x BHI %#x BHIE %#x\n",
        why, rd(bar, 0x128), rd(bar, 0x12c), rd(bar, 0x28), rd(bar, 0x224));
    hakiospcie_tl("QMI probe: fault %s: SMMU CB FSR %#x FAR %#llx SCTLR %#x TTBR0 %#x, global %#x SID %#x\n",
        why, fsr, far, sctlr, ttbr0, global, sid);
    hakiospcie_tl("QMI probe: fault %s: windows mapped %#llx %#llx, control %#llx\n",
        why, (unsigned long long)WIFI_DMA_IOVA, (unsigned long long)(WIFI_DMA_IOVA + WIFI_DMA_SIZE),
        (unsigned long long)dma_space.control);
    if ((rd(bar, 0x128) & 0x3fu) == 3u) {
        scan_radio_words(400);            /* the firmware has crashed: ask it what it was doing */
    }
}

void
hakiospcie_wifi_mhi_state(unsigned *ee, unsigned *bhi, unsigned *bhie)
{
    if (bar == 0) {
        *ee = *bhi = *bhie = 0xffffffffu;   /* nothing mapped: say so rather than fault */
        return;
    }
    *ee = rd(bar, 0x128);           /* MHISTATUS: bits 5..0 are the execution environment */
    *bhi = rd(bar, 0x28);           /* BHI interrupt status */
    *bhie = rd(bar, 0x224);         /* BHI error status */
}

/*
 * Send a wlan-mode request ourselves.  ath11k's own path refuses mode 1 (FTM) with -EINVAL before the
 * frame reaches the QRTR link, and FTM is the one mode in which this firmware is expected to start the
 * WLAN MAC without a calibration.  Frame: 00 xx 00 22 00 0b 00 | 01 04 00 <mode> 00 00 00 | 10 01 00 00.
 */
int
hakios_qmi_mode_send(unsigned mode)
{
    uint8_t frame[18];
    static uint32_t txn = 0x40;

    if (qrtr_send_raw == 0 || ipcr.channels == 0 || ipcr.service_port == 0) {
        return -1;
    }
    txn = (txn + 1) & 0xffff;
    frame[0] = 0x00;
    frame[1] = (uint8_t)(txn & 0xff);
    frame[2] = (uint8_t)((txn >> 8) & 0xff);
    frame[3] = 0x22;
    frame[4] = 0x00;
    frame[5] = 0x0b;
    frame[6] = 0x00;
    frame[7] = 0x01; frame[8] = 0x04; frame[9] = 0x00;
    frame[10] = (uint8_t)mode; frame[11] = 0x00; frame[12] = 0x00; frame[13] = 0x00;
    frame[14] = 0x10; frame[15] = 0x01; frame[16] = 0x00; frame[17] = 0x00;
    hakiospcie_tl("QMI probe: the mode %u frame goes out by hand\n", mode);
    return ipcr_qrtr_send(1, 0x4000u, ipcr.service_node, ipcr.service_port, frame, sizeof(frame)) > 0 ? 0 : -1;
}
