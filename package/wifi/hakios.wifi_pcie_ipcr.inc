/* Part of hakios.wifi_pcie.c: MHI events, channel start/stop, QRTR delivery and IPCR probe (included in order). */
static bool ipcr_receive(const uint8_t *data, unsigned size) {
	if (wifi_grant) { qrtr_grant_for(data, size); }
    hakiospcie_note_memory_request(data, size);
    if (driver_runtime.enabled) {
        ipcr.rx_packets++;
        if (ipcr.rx_packets <= 40) {
            static const char hex[] = "0123456789abcdef";
            char line[3 * 32 + 1];
            unsigned shown = size < 32 ? size : 32;
            unsigned n = 0;
            for (unsigned i = 0; i < shown; i++) {
                line[n++] = hex[(data[i] >> 4) & 0xf];
                line[n++] = hex[data[i] & 0xf];
                line[n++] = ' ';
            }
            line[n] = '\0';
            hakiospcie_tl("wifi-pcie: runtime inbound %u bytes (packet %u): %s\n", size, ipcr.rx_packets, line);
        }
        return driver_receive(data, size);
    }
    struct hakiospcie_qrtr_header header = {0};
    unsigned offset;
    if (size >= sizeof(header) && data[0] == 1) {
        memcpy(&header, data, sizeof(header)); offset = sizeof(header);
    } else if (size >= 16 && data[0] == 3) {
        header.type = data[1]; header.confirm = data[2] & 1;
        memcpy(&header.size, data + 4, 4);
        header.source_node = data[8] | (data[9] << 8); header.source_port = data[10] | (data[11] << 8);
        header.dest_node = data[12] | (data[13] << 8); header.dest_port = data[14] | (data[15] << 8);
        if (header.source_port == 0xfffe) { header.source_port = QRTR_CONTROL_PORT; }
        if (header.dest_port == 0xfffe) { header.dest_port = QRTR_CONTROL_PORT; }
        offset = 16 + data[3];
    } else { hakiospcie_tl("wifi-pcie: IPCR packet has unsupported QRTR version/length\n"); return false; }
    if (offset > size || !header.size || header.size > size - offset) { return false; }
    ipcr.rx_packets++;
    if (ipcr.rx_packets <= 40) {
        hakiospcie_tl("wifi-pcie: QRTR packet type %u payload %u bytes from node %u port %#x to node %u port %#x\n",
            header.type, header.size, header.source_node, header.source_port,
            header.dest_node, header.dest_port);
    }
    if (wifi_qrtr_resume && header.type == 1 && header.dest_port != QRTR_CONTROL_PORT) {
        struct hakiospcie_qrtr_control grant = {7, {header.source_node, header.source_port, 0, 0}};
        hakiospcie_tl("QMI probe: granting the radio a qrtr credit for frame %u\n", ipcr.rx_packets);
        if (!ipcr_qrtr_send(7, header.dest_port, header.source_node, header.source_port,
            &grant, sizeof(grant))) { return false; }
    }
    if (header.confirm) {
        struct hakiospcie_qrtr_control resume = {7, {header.dest_node, header.dest_port, 0, 0}};
        if (!ipcr_qrtr_send(7, header.dest_port, header.source_node, header.source_port, &resume, sizeof(resume))) { return false; }
    }
    if (header.dest_port == QRTR_CONTROL_PORT && header.size >= 4) {
        struct hakiospcie_qrtr_control control = {0};
        memcpy(&control, data + offset, header.size < sizeof(control) ? header.size : sizeof(control));
        if (control.command == 2) {
            ipcr.hellos++;
            if (!ipcr.hello_sent) {
                struct hakiospcie_qrtr_control hello = {2, {0}};
                if (!ipcr_qrtr_send(2, QRTR_CONTROL_PORT, header.source_node, QRTR_CONTROL_PORT, &hello, sizeof(hello))) { return false; }
                ipcr.hello_sent = true;
            }
        } else if (control.command == 4 && header.size >= sizeof(control)) {
            ipcr.services++;
            hakiospcie_tl("wifi-pcie: QRTR service %#x version %u instance %u announced at node %u port %#x\n",
                control.words[0], control.words[1] & 255, control.words[1] >> 8,
                control.words[2], control.words[3]);
            if (control.words[0] == 0x45 && (control.words[1] & 255) == 1) {
                ipcr.service_node = control.words[2]; ipcr.service_port = control.words[3];
                ipcr.service_instance = control.words[1] >> 8;
                if (size <= sizeof(ipcr.announcement)) {
                    memcpy(ipcr.announcement, data, size); ipcr.announcement_length = size;
                }
            }
        }
    } else if (header.type == 1) {
        /* The radio re-announces its ports on every boot; follow the address its
         * answers actually come from instead of dropping the frame. */
        if (header.source_node != ipcr.service_node || header.source_port != ipcr.service_port) {
            hakiospcie_tl("wifi-pcie: QMI reply from node %u port %#x (adopted; was node %u port %#x)\n",
                header.source_node, header.source_port, ipcr.service_node, ipcr.service_port);
            ipcr.service_node = header.source_node;
            ipcr.service_port = header.source_port;
        }
        const uint8_t *qmi = data + offset;
        if (header.size < 7) { return false; }
        unsigned transaction = qmi[1] | (qmi[2] << 8), message = qmi[3] | (qmi[4] << 8);
        unsigned payload = qmi[5] | (qmi[6] << 8);
        if (payload != header.size - 7) { return false; }
        hakiospcie_tl("wifi-pcie: QMI packet type %u transaction %u message %#x payload %u bytes\n", qmi[0], transaction, message, payload);
        if (qmi[0] == 2 && transaction == ipcr.transaction && message == ipcr.message) {
            unsigned at = 7;
            while (at + 3 <= header.size) {
                unsigned type = qmi[at], length = qmi[at + 1] | (qmi[at + 2] << 8); at += 3;
                if (length > header.size - at) { return false; }
                if (type == 2 && length == 4) {
                    unsigned result = qmi[at] | (qmi[at + 1] << 8), error = qmi[at + 2] | (qmi[at + 3] << 8);
                    ipcr.response_seen = true; ipcr.response_result = result; ipcr.response_error = error;
                    hakiospcie_tl("wifi-pcie: WLFW response message %#x result %u error %u\n", message, result, error);
                    if (message == 0x24) {
                        ipcr.capability_seen = true; ipcr.capability_ok = result == 0 && error == 0;
                        ipcr.capability_count++;
                        hakiospcie_tl("wifi-pcie: WLFW capability response result %u error %u\n", result, error);
                    }
                }
                at += length;
            }
            if (at != header.size) { return false; }
        } else if (qmi[0] == 4 && message == 0x35) {
            unsigned at = 7;
            hakiospcie_tl("QMI probe: 0x35 in, %u bytes: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                header.size, qmi[0], qmi[1], qmi[2], qmi[3], qmi[4], qmi[5], qmi[6], qmi[7]);
            while (at + 3 <= header.size) {
                unsigned type = qmi[at], length = qmi[at + 1] | (qmi[at + 2] << 8); at += 3;
                hakiospcie_tl("QMI probe: tlv type %u length %u\n", type, length);
                if (length > header.size - at) { hakiospcie_tl("QMI probe: tlv overruns\n"); return false; }
                if (type == 1) {
                    if (!length || !qmi[at] || qmi[at] > 16 || ipcr.memory_count) {
                        hakiospcie_tl("QMI probe: count %u length %u refused\n", qmi[at], length);
                        return false;
                    }
                    unsigned count = qmi[at], pos = at + 1, end = at + length;
                    for (unsigned i = 0; i < count; i++) {
                        if (end - pos < 9) { hakiospcie_tl("QMI probe: segment %u short\n", i); return false; }
                        memcpy(&ipcr.memory[i].size, qmi + pos, 4);
                        memcpy(&ipcr.memory[i].type, qmi + pos + 4, 4);
                        unsigned configs = qmi[pos + 8]; pos += 9;
                        if (configs > 2 || configs * 13 > end - pos) {
                            hakiospcie_tl("QMI probe: segment %u configs %u bad\n", i, configs);
                            return false;
                        }
                        ipcr.memory[i].configs = configs; pos += configs * 13;
                        hakiospcie_tl("wifi-pcie: WLFW memory request %u type %u bytes %u configs %u\n",
                            i, ipcr.memory[i].type, ipcr.memory[i].size, configs);
                    }
                    if (pos != end) { hakiospcie_tl("QMI probe: %u bytes left over\n", end - pos); return false; }
                    ipcr.memory_count = count;
                    hakiospcie_tl("QMI probe: the request is understood, %u segments\n", count);
                }
                at += length;
            }
            if (at != header.size) { hakiospcie_tl("QMI probe: ended at %u of %u\n", at, header.size); return false; }
        } else if (qmi[0] == 4 && message == 0x37) {
            ipcr.memory_ready = true;
            hakiospcie_tl("wifi-pcie: WLFW firmware memory ready indication\n");
        }
    }
    /* The worker that normally routes packets is gone after a cold re-attach;
     * hand the frame to the router here so the QMI session sees it. */
    hakios_qrtr_deliver(data, size);
    return true;
}
static bool ipcr_transfer_event(unsigned channel, unsigned code, uint64_t pointer, unsigned length) {
    if (!ipcr.channels || (channel != 20 && channel != 21)) { return false; }
    unsigned ring_offset = channel == 20 ? 0x3600 : 0x3800;
    uint64_t base = WIFI_MHI_IOVA + ring_offset;
    if (code == 6) {
        unsigned index = channel == 20 ? ipcr.tx_write : ipcr.rx_write;
        mhi_write_address(mhi.channel_db + channel * 8, base + index * 16);
        return true;
    }
    unsigned slots = channel == 20 ? 32u : mhi_rx_slots;
    if ((code != 2 && code != 4) || !hakiospcie_mhi_pointer_valid(pointer, base, slots)) {
        hakiospcie_tl("QMI probe: RX rejected ch %u code %u length %u pointer %#llx\n",
            channel, code, length, (unsigned long long)pointer);
        return false;
    }
    unsigned index = (unsigned)((pointer - base) / 16);
    if (channel == 20) {
        unsigned outstanding = (ipcr.tx_write - ipcr.tx_read) & 31;
        unsigned done = ((index - ipcr.tx_read) & 31) + 1;
        if (!outstanding || done > outstanding) { return false; }
        ipcr.tx_read = hakiospcie_mhi_next(index, 32); ipcr.tx_completed += done;
        return true;
    }
    if (index != ipcr.rx_read || !length || length > MHI_IPCR_RX_MTU) {
        hakiospcie_tl("QMI probe: RX out of order ch %u index %u rx_read %u length %u\n",
            channel, index, ipcr.rx_read, length);
        return false;
    }
    vm_offset_t buffer = dma_space.extra + MHI_IPCR_RX + index * MHI_IPCR_RX_MTU;
    /* RX buffers are never written by the CPU after initial zero/flush. */
    dma_flush(buffer, MHI_IPCR_RX_MTU);
    bool ok = ipcr_receive((const uint8_t *)buffer, length);
    dma_flush(buffer, MHI_IPCR_RX_MTU);
    if (!ok) { return false; }
    if (wifi_credit) {
        uint32_t cnode = ipcr.service_node ? ipcr.service_node : 7u;
        uint32_t cport = ipcr.service_node ? ipcr.service_port : 1u;
        struct hakiospcie_qrtr_control resume = {5, {cnode, cport, 0, 0}};
        if (!ipcr_qrtr_send(5, QRTR_CONTROL_PORT, cnode, QRTR_CONTROL_PORT,
            &resume, sizeof(resume))) {
            hakiospcie_tl("QMI probe: the credit for frame %u did not leave\n", ipcr.rx_packets);
        }
    }
    if (wifi_no_return) {
        hakiospcie_tl("QMI probe: the slot %u is left as the radio left it; nothing is handed back\n", index);
        ipcr.rx_packets++;
        return true;
    }
    /* HAKIOS: rewrite the slot the radio just used before giving it back.  A transfer element the radio
     * has written into does not describe a buffer any more (word 0 holds the bytes it sent, word 1 a
     * completion status), so leaving it as it is slowly drains the ring of usable slots. */
    {
        volatile struct hakiospcie_mhi_element *slot = (void *)(dma_space.control + ring_offset + index * 16);
        slot->pointer = WIFI_MHI_IOVA + MHI_IPCR_RX + index * MHI_IPCR_RX_MTU;
        slot->word0 = MHI_IPCR_RX_MTU;
        slot->word1 = (2u << 16) | (1u << 9);
        dma_flush((vm_offset_t)slot, 16);
        if (ipcr.rx_packets <= 12) {
            hakiospcie_tl("QMI probe: the buffer is handed back: slot %u now %#llx %#x %#x\n",
                index, (unsigned long long)slot->pointer, slot->word0, slot->word1);
        }
    }
    ipcr.rx_read = hakiospcie_mhi_next(ipcr.rx_read, mhi_rx_slots);
    ipcr.rx_write = hakiospcie_mhi_next(ipcr.rx_write, mhi_rx_slots);
    if (ipcr.rx_packets <= 40) {
        /* HAKIOS: the radio goes quiet partway through a download; these are
         * the four numbers that say whether the host gave its buffers back. */
        uint64_t ev = ((uint64_t)rd(dma_space.control + 0x800 + 1 * 44, 32) << 32) |
            rd(dma_space.control + 0x800 + 1 * 44, 28);
        hakiospcie_tl("QMI ring: in %u of %u bytes at index %u; rx read %u write %u; "
            "event read %#llx consumed %u returned %u; rx packets %u\n",
            length, MHI_IPCR_RX_MTU, index, ipcr.rx_read, ipcr.rx_write,
            (unsigned long long)ev, mhi.consumed[1], mhi.returned[1], ipcr.rx_packets);
    }
    uint64_t write = base + ipcr.rx_write * 16;
    mhi_context_address(dma_space.control + 21 * 44, 28, write);
    mhi_wake_pulse();
    mhi_write_address(mhi.channel_db + 21 * 8, write);
    return true;
}

static bool mhi_events(void) {

    if (!mhi_dma_ok()) { return false; }
    for (unsigned n = 0; n < 3; n++) {
        uint64_t base = WIFI_MHI_IOVA + mhi_ring_offset[n];
        unsigned budget = mhi_ring_count[n];
        bool recycled = false;
        while (budget--) {
            __asm__ volatile("dmb oshld" ::: "memory");
            vm_offset_t context = dma_space.control + 0x800 + n * 44;
            uint64_t pointer = ((uint64_t)rd(context, 32) << 32) | rd(context, 28);
            if (!hakiospcie_mhi_pointer_valid(pointer, base, mhi_ring_count[n])) {
                hakiospcie_tl("wifi-pcie: MHI event ring %u invalid read pointer %#llx\n", n, pointer);
                for (unsigned word = 0; word < 11; word++) {
                    hakiospcie_tl("wifi-pcie: MHI context %u word %u = %#x\n", n, word, rd(context, 4 * word));
                }
                vm_offset_t event_base = dma_space.control + mhi_ring_offset[n];
                hakiospcie_tl("wifi-pcie: MHI first event words %#x %#x %#x %#x next %#x %#x %#x %#x\n",
                    rd(event_base, 0), rd(event_base, 4), rd(event_base, 8), rd(event_base, 12),
                    rd(event_base, 16), rd(event_base, 20), rd(event_base, 24), rd(event_base, 28));
                return false;
            }
            if (pointer == base + mhi.consumed[n] * 16) { break; }
            volatile struct hakiospcie_mhi_element *event = (void *)(dma_space.control +
                mhi_ring_offset[n] + mhi.consumed[n] * 16);
            uint32_t word0 = event->word0, word1 = event->word1;
            unsigned type = (word1 >> 16) & 255, value = word0 >> 24;
            if (n == 0) {
                hakiospcie_tl("wifi-pcie: MHI event ring 0 raw word0 %#x word1 %#x at %#llx\n",
                    word0, word1, (unsigned long long)(base + mhi.consumed[n] * 16));
            }
            if (mhi.events < 32) {
                hakiospcie_tl("wifi-pcie: MHI event ring %u type %#x value %u channel %u\n", n, type, value, word1 >> 24);
            }
            mhi.events++;
            if (type == 0x20) {
                if (value == 2) { mhi.m0_seen = true; mhi.m0_events++; radio_woke(); }
                else if (value == 3) { radio_wants_sleep(); }
                else if (value == 0xff) {
                    /* HAKIOS: the radio reports 0xff here right after it is handed its
                     * memory. Nobody made it say that on 15 November, so keep reading
                     * events and log what the entry really held. */
                    hakiospcie_tl("wifi-pcie: MHI event ring %u says 0xff: word0 %#x word1 %#x "
                        "read %#llx consumed %u returned %u; carrying on\n", n, word0, word1,
                        (unsigned long long)(base + mhi.consumed[n] * 16), mhi.consumed[n],
                        mhi.returned[n]);
                }
            } else if (type == 0x40) {
                mhi.ee_events++;
                if (value == 2 || value == 4) { mhi.mission_seen = true; }
                if (value == 3) { return false; } /* crash-dump environment */
            } else if (type == 0x21) {
                if (!ipcr.pending_command || event->pointer != ipcr.pending_command || value != 1) {
                    hakiospcie_tl("wifi-pcie: IPCR command completion mismatch code %u\n", value);
                    return false;
                }
                ipcr.command_code = value;
            } else if (type == 0x22) {
                if (!ipcr_transfer_event(word1 >> 24, value, event->pointer, word0 & 0xffff)) { return false; }
            } else if (type != 0x50) {
                hakiospcie_tl("wifi-pcie: unsupported MHI event type %#x\n", type);
                return false;
            }
            mhi.consumed[n] = hakiospcie_mhi_next(mhi.consumed[n], mhi_ring_count[n]);
            mhi.returned[n] = hakiospcie_mhi_next(mhi.returned[n], mhi_ring_count[n]);
            wr(context + 36, (uint32_t)(base + mhi.returned[n] * 16));
            wr(context + 40, 0);
            recycled = true;
        }
        if (recycled) {
            __asm__ volatile("dsb sy" ::: "memory");
            mhi_write_address(mhi.event_db + n * 8, base + mhi.returned[n] * 16);
        }
    }
    return mhi_dma_ok();
}
/* Give MHI's interrupt writes a valid owned destination even while polling.
 * This is a DMA mailbox, not a GIC interrupt: SMMU protects it like the rings. */
static bool mhi_msi_prepare(void) {
    unsigned next = rd(config, 0x34) & 255;
    for (unsigned count = 0; count < 32 && next; count++) {
        if (next < 0x40 || next > 0xe8 || (next & 3)) { return false; }
        uint32_t cap = rd(config, next);
        if ((cap & 255) != 5) { next = (cap >> 8) & 255; continue; }
        uint32_t control = cap >> 16;
        hakiospcie_tl("wifi-pcie: PCI MSI capability %#x control %#x\n", next, control);
        if ((control & 1) || ((control >> 1) & 7) < 2) { return false; }
        msi_offset = next; msi_old_control = control;
        msi_data_offset = next + ((control & 0x80) ? 12 : 8);
        msi_mask_offset = msi_data_offset + 4;
        msi_old_low = rd(config, next + 4); msi_old_high = (control & 0x80) ? rd(config, next + 8) : 0;
        msi_old_data = rd(config, msi_data_offset) & 0xffff;
        if (control & 0x100) { msi_old_mask = rd(config, msi_mask_offset); }
        msi_saved = true;
        wr(dma_space.control + 0x1800, 0xfeed0000);
        wr(config + next + 4, (uint32_t)(WIFI_MHI_IOVA + 0x1800));
        if (control & 0x80) { wr(config + next + 8, 0); }
        wr16(config + msi_data_offset, 0x100);
        if (control & 0x100) { wr(config + msi_mask_offset, msi_old_mask & ~15u); }
        wr16(config + next + 2, (control & ~0x70u) | 0x21u); /* four messages */
        bool ok = ((rd(config, next) >> 16) & 0x71) == 0x21 &&
            rd(config, next + 4) == WIFI_MHI_IOVA + 0x1800 &&
            (!(control & 0x80) || !rd(config, next + 8));
        hakiospcie_tl("wifi-pcie: PCI MSI owned-mailbox configuration %s; four vectors, CPU IRQ disabled\n", ok ? "verified" : "failed");
        return ok;
    }
    return false;
}

static bool mhi_ready(void) {
    if (!dma_space.control || (rd(bar, 0x38) & 2) || !(rd(bar, 0x48) & 1) ||
        rd(bar, 0x128) != 1) { return false; }
    if (!mhi_msi_prepare()) { return false; }
    mhi.channel_db = rd(bar, 0x18); mhi.event_db = rd(bar, 0x20);
    if (mhi.channel_db < 0x100 || mhi.channel_db > 0x1ff000 || (mhi.channel_db & 7) ||
        mhi.event_db < 0x100 || mhi.event_db > 0x1ff000 || (mhi.event_db & 7)) { return false; }
    hakiospcie_tl("wifi-pcie: MHI control alias physical %#llx cached physical %#llx next %#llx\n",
        kvtophys(dma_space.control), mhi_extra_pa(dma_space.extra), mhi_extra_pa(dma_space.extra + 0x3000));
    volatile struct hakiospcie_mhi_context *channels = (void *)dma_space.control;
    volatile struct hakiospcie_mhi_context *events = (void *)(dma_space.control + 0x800);
    volatile struct hakiospcie_mhi_context *command = (void *)(dma_space.control + 0xc00);
    /* IPCR is channel pair 20/21 in this board's original MHI configuration.
     * Leave all channels disabled until a later explicit START command. */
    channels[20].type = 1; channels[20].index = 1;
    channels[21].type = 2; channels[21].index = 1;
    for (unsigned i = 0; i < 3; i++) {
        uint64_t base = WIFI_MHI_IOVA + mhi_ring_offset[i];
        events[i].type = 1;
        events[i].index = i == 2 ? 0 : i + 1;
        events[i].base = base; events[i].length = mhi_ring_count[i] * 16;
        events[i].read = base; events[i].write = base + (mhi_ring_count[i] - 1) * 16;
        mhi.returned[i] = mhi_ring_count[i] - 1;
        /* a re-attach reuses the arena, so the host-side cursors of the
         * previous session would read zeroed records; start them over */
        mhi.consumed[i] = 0;
    }
    command->base = WIFI_MHI_IOVA + 0x3400; command->length = 32 * 16;
    command->read = command->write = command->base;
    mhi.events = 0; mhi.m0_events = 0; mhi.ee_events = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned n = 0; n < 3; n++) {
        vm_offset_t context = dma_space.control + 0x800 + n * 44;
        hakiospcie_tl("wifi-pcie: MHI context %u before publish cfg/type/index %#x/%#x/%#x base %#x:%#x len %#x:%#x rp %#x:%#x wp %#x:%#x\n",
            n, rd(context, 0), rd(context, 4), rd(context, 8), rd(context, 16), rd(context, 12),
            rd(context, 24), rd(context, 20), rd(context, 32), rd(context, 28), rd(context, 40), rd(context, 36));
        if (rd(context, 12) != WIFI_MHI_IOVA + mhi_ring_offset[n] || rd(context, 16) != 0 ||
            rd(context, 28) != WIFI_MHI_IOVA + mhi_ring_offset[n] || rd(context, 32) != 0) {
            hakiospcie_tl("wifi-pcie: MHI context readback before publish failed\n");
            return false;
        }
    }
    mhi_write_address(mhi.channel_db + 127 * 8, 0);
    mhi_write_address(0x58, WIFI_MHI_IOVA);
    mhi_write_address(0x60, WIFI_MHI_IOVA + 0x800);
    mhi_write_address(0x68, WIFI_MHI_IOVA + 0xc00);
    wr(bar + 0x10, (rd(bar, 0x10) & 0xffff) | (3u << 16));
    /* Match the original board's advertised MHI window. This advertises
     * addresses only: SMMU still maps just our two bounded allocations. */
    mhi_write_address(0x80, 0xa0000000ull);
    mhi_write_address(0x88, 0xb0000000ull);
    mhi_write_address(0x98, 0xa0000000ull);
    mhi_write_address(0xa0, 0xb0000000ull);
    if (wifi_a24) { wr(bar + 0xa24, 0xfd100000u); }
    /* The original board writes the same four window words and one more at
     * 0xa24 (0xfd100000); read every one of them back, because the firmware
     * is the party that trusts them. */
    hakiospcie_tl("wifi-pcie: MHI window readback %#x:%#x %#x:%#x cfg %#x ctrl %#x a24 %#x bhi %#x bhie %#x\n",
        rd(bar, 0x80), rd(bar, 0x88), rd(bar, 0x98), rd(bar, 0xa0),
        rd(bar, 0x10), rd(bar, 0x38), rd(bar, 0xa24), rd(bar, 0x100), rd(bar, 0x224));
    if (rd(bar, 0x58) != WIFI_MHI_IOVA || rd(bar, 0x60) != WIFI_MHI_IOVA + 0x800 ||
        ((rd(bar, 0x10) >> 16) & 0xffff) != 3) { return false; }
    for (unsigned i = 0; i < 3; i++) { mhi_write_address(mhi.event_db + i * 8, events[i].write); }
    hakiospcie_tl("wifi-pcie: MHI contexts published NER 3 CHDB %#x ERDB %#x CFG %#x VER %#x; requesting M0\n", mhi.channel_db, mhi.event_db, rd(bar, 0x10), rd(bar, 8));
    wr(bar + 0x38, 2u << 8);
    mhi_write_address(mhi.channel_db + 127 * 8, 1); /* keep firmware awake */
    bool ready = false;
    for (unsigned i = 0; i < 5000; i++) {
        if (!mhi_events()) { break; }
        uint32_t status = rd(bar, 0x48);
        if ((status & 4) || ((status >> 8) & 255) == 0xff) { break; }
        if (((status >> 8) & 255) == 2 && mhi.m0_seen) { ready = true; break; }
        pause_us(1000);
    }
    hakiospcie_tl("wifi-pcie: MHI ready result status %#x EE %u events %u M0events %u EEevents %u FSR %#x global %#x\n",
        rd(bar, 0x48), rd(bar, 0x128), mhi.events, mhi.m0_events, mhi.ee_events,
        rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    hakiospcie_tl("wifi-pcie: MHI MSI mailbox %#x\n", rd(dma_space.control, 0x1800));
    if (!ready || !mhi_dma_ok()) { return false; }
    hakiospcie_tl("wifi-pcie: stage 18 MHI M0 confirmed by device-written event; polling transport ready\n");
    return true;
}
static bool rddm_vec_prepare(void) {
    static const uint32_t sequence = 0x1a2b3c4du;
    unsigned bhie;

    if (!wifi_rddm_vec) { return true; }
    if (rddm_vec_ready) { return true; }
    if (!dma_space.owned || !dma_space.control) { return false; }
    bhie = rd(bar, 0x2c);
    if (bhie < 0x100 || bhie > 0x1fff00 || bhie & 3) { return false; }
    volatile struct hakiospcie_bhie_vector *vectors =
        (void *)(dma_space.control + 0x1400);
    memset((void *)vectors, 0, WIFI_RDDM_VECTORS * sizeof(*vectors));
    uint64_t at = WIFI_RDDM_IOVA;
    for (unsigned i = 0; i < WIFI_RDDM_VECTORS; i++) {
        unsigned size = i + 1 == WIFI_RDDM_VECTORS ? WIFI_RDDM_LAST_SIZE :
            WIFI_RDDM_SEGMENT_SIZE;
        if (!dma_allocate_at(size, true, at, &rddm_vec_memory[i], &rddm_vec_iova[i])) {
            hakiospcie_tl("wifi-pcie: RDDM vector %u could not allocate %#x bytes at %#llx\n",
                i, size, (unsigned long long)at);
            return false;
        }
        memset((void *)rddm_vec_memory[i], 0, size);
        vectors[i].address = rddm_vec_iova[i];
        vectors[i].length = size;
        rddm_vec_count++;
        at += size + PAGE_SIZE;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    mhi_write_address(bhie + 0x60, WIFI_MHI_IOVA + 0x1400);
    wr(bar + bhie + 0x68, WIFI_RDDM_VECTORS * sizeof(*vectors));
    wr(bar + bhie + 0x70, rd(bar, bhie + 0x70) & 0xc0000000u);
    wr(bar + bhie + 0x70, (rd(bar, bhie + 0x70) & 0xc0000000u) | sequence);
    if (rd(bar, bhie + 0x60) != (uint32_t)(WIFI_MHI_IOVA + 0x1400) ||
        rd(bar, bhie + 0x64) != 0 || rd(bar, bhie + 0x68) != 0x90 ||
        (rd(bar, bhie + 0x70) & 0x3fffffffu) != sequence) {
        hakiospcie_tl("wifi-pcie: RDDM vector register readback failed: %#x:%#x %#x %#x\n",
            rd(bar, bhie + 0x64), rd(bar, bhie + 0x60), rd(bar, bhie + 0x68),
            rd(bar, bhie + 0x70));
        return false;
    }
    rddm_vec_ready = true;
    hakiospcie_tl("wifi-pcie: RDDM RX vectors published: table %#llx size %#x, %u buffers, %#x bytes\n",
        (unsigned long long)(WIFI_MHI_IOVA + 0x1400), WIFI_RDDM_VECTORS * 16,
        rddm_vec_count, 8u * WIFI_RDDM_SEGMENT_SIZE + WIFI_RDDM_LAST_SIZE);
    return true;
}

static bool mhi_full_firmware(void) {
    uint64_t size = 0;
    const char *name = wifi_fw[0] ? wifi_fw : "amss.bin";
    const uint8_t *image = hakios_image_file("fw", name, &size, NULL);
    /* mars's own build of the same QCA6490 firmware (see firmware_probe above). */
    uint32_t crc = image ? wifi_crc32(image, size) : 0;
    if (!image || !size || size > (32u << 20) ||
        (!wifi_fw[0] && (size != 5236304 || crc != 0xb4376a2au))) { return false; }
    if (wifi_fw[0]) {
        hakiospcie_tl("wifi-pcie: firmware %s: %llu bytes, crc %#x, identity not checked\n",
            name, (unsigned long long)size, crc);
    }
    unsigned bhie = rd(bar, 0x2c);
    if (bhie < 0x100 || bhie > 0x1fff00 || bhie & 3) { return false; }
    if (!rddm_vec_prepare()) {
        hakiospcie_tl("wifi-pcie: continuing without the RDDM receive vectors\n");
    }
    vm_offset_t copy = dma_space.extra + 0x20000;
    memcpy((void *)copy, image, size);
    if (wifi_crc32((const uint8_t *)copy, size) != crc) { return false; }
    dma_flush(copy, size);
    volatile struct hakiospcie_bhie_vector *vectors = (void *)(dma_space.control + 0x1000);
    unsigned count = 0;
    for (unsigned offset = 0; offset < size; offset += WIFI_DMA_SIZE) {
        vectors[count].address = WIFI_MHI_IOVA + 0x20000 + offset;
        vectors[count].length = size - offset < WIFI_DMA_SIZE ? size - offset : WIFI_DMA_SIZE;
        count++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    hakiospcie_tl("wifi-pcie: stage 19 BHIE original firmware %u bytes, %u vectors, offset %#x\n", (unsigned)size, count, bhie);
    mhi_write_address(bhie + 0x2c, WIFI_MHI_IOVA + 0x1000);
    wr(bar + bhie + 0x34, count * sizeof(*vectors));
    wr(bar + bhie + 0x3c, (rd(bar, bhie + 0x3c) & 0xc0000000u) | 2);
    bool complete = false;
    for (unsigned i = 0; i < 15000; i++) {
        if (!mhi_events()) { break; }
        uint32_t status = rd(bar, bhie + 0x44), ee = rd(bar, 0x128), state = rd(bar, 0x48);
        if ((status >> 30) == 3 || ee == 3 || (state & 4)) { break; }
        if ((status >> 30) == 2 && (ee == 2 || ee == 4) && mhi.mission_seen) { complete = true; break; }
        pause_us(1000);
    }
    hakiospcie_tl("wifi-pcie: BHIE result status %#x EE %u MHI %#x events %u mission_event %u FSR %#x global %#x\n",
        rd(bar, bhie + 0x44), rd(bar, 0x128), rd(bar, 0x48), mhi.events, mhi.mission_seen,
        rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    if (!complete || !mhi_dma_ok()) { return false; }
    hakiospcie_tl("wifi-pcie: stage 19 full firmware running; mission environment confirmed by event; no SMMU fault\n");
    return true;
}
static bool ipcr_stop_command(unsigned channel) {
    unsigned index = ipcr.command_next;
    uint64_t address = WIFI_MHI_IOVA + 0x3400 + index * 16;
    volatile struct hakiospcie_mhi_element *command = (void *)(dma_space.control + 0x3400 + index * 16);
    command->pointer = 0; command->word0 = 0; command->word1 = (channel << 24) | (0x13u << 16);
    ipcr.pending_command = address; ipcr.command_code = 0;
    ipcr.command_next = hakiospcie_mhi_next(index, 32);
    uint64_t write = WIFI_MHI_IOVA + 0x3400 + ipcr.command_next * 16;
    mhi_context_address(dma_space.control + 0xc00, 36, write);
    __asm__ volatile("dsb sy" ::: "memory");
    mhi_write_address(0x70, write);
    for (unsigned i = 0; i < 3000 && !ipcr.command_code; i++) {
        if (!mhi_events()) { return false; }
        pause_us(1000);
    }
    hakiospcie_tl("wifi-pcie: IPCR channel %u STOP completion %u\n", channel, ipcr.command_code);
    ipcr.pending_command = 0;
    return ipcr.command_code == 1;
}
static bool ipcr_start_command(unsigned channel) {
    unsigned index = ipcr.command_next;
    uint64_t address = WIFI_MHI_IOVA + 0x3400 + index * 16;
    volatile struct hakiospcie_mhi_element *command = (void *)(dma_space.control + 0x3400 + index * 16);
    command->pointer = 0; command->word0 = 0; command->word1 = (channel << 24) | (0x12u << 16);
    ipcr.pending_command = address; ipcr.command_code = 0;
    ipcr.command_next = hakiospcie_mhi_next(index, 32);
    uint64_t write = WIFI_MHI_IOVA + 0x3400 + ipcr.command_next * 16;
    mhi_context_address(dma_space.control + 0xc00, 36, write);
    __asm__ volatile("dsb sy" ::: "memory");
    mhi_write_address(0x70, write);
    for (unsigned i = 0; i < 3000 && !ipcr.command_code; i++) {
        if (!mhi_events()) { return false; }
        pause_us(1000);
    }
    hakiospcie_tl("wifi-pcie: IPCR channel %u START completion %u\n", channel, ipcr.command_code);
    ipcr.pending_command = 0;
    return ipcr.command_code == 1;
}
static bool ipcr_qmi_request(unsigned message, const void *payload, unsigned length) {
    uint8_t request[192] = {0};
    if (length > sizeof(request) - 7 || ipcr.transaction == 0xffff) { return false; }
    unsigned transaction = ++ipcr.transaction;
    ipcr.message = message; ipcr.response_seen = false;
    request[1] = transaction; request[2] = transaction >> 8;
    request[3] = message; request[4] = message >> 8;
    request[5] = length; request[6] = length >> 8;
    if (length) { memcpy(request + 7, payload, length); }
    if (!ipcr_qrtr_send(1, 0x4000, ipcr.service_node, ipcr.service_port, request, length + 7)) { return false; }
    for (unsigned i = 0; i < 5000 && !ipcr.response_seen; i++) {
        if (!mhi_events()) { return false; }
        pause_us(1000);
    }
    if (!ipcr.response_seen) {
        /* HAKIOS: no answer came; say what the rings looked like when it stopped. */
        uint64_t ev = ((uint64_t)rd(dma_space.control + 0x800 + 1 * 44, 32) << 32) |
            rd(dma_space.control + 0x800 + 1 * 44, 28);
        hakiospcie_tl("QMI wait: no answer to 0x%x; rx read %u write %u packets %u; "
            "event read %#llx consumed %u returned %u; events %u; FSR %#x global %#x\n",
            message, ipcr.rx_read, ipcr.rx_write, ipcr.rx_packets,
            (unsigned long long)ev, mhi.consumed[1], mhi.returned[1], mhi.events,
            rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    }
    return ipcr.response_seen && !ipcr.response_result && !ipcr.response_error;
}
/* HAKIOS: the firmware accepts the off mode and then stops answering QMI for
 * good, while the vendor stack never sees its own off acknowledged. Put the
 * link back together the way the cold boot does -- M0 again, both IPCR channels
 * stopped and rebuilt, a fresh QRTR hello -- so a second host registration and
 * a mission request have somewhere to go. */
int
hakios_qmi_link_revive(void)
{
	if (!link_started || !bar || !ipcr.channels) { return 0; }
	uint32_t ee = rd(bar, 0x128);
	hakiospcie_tl("QMI probe: reviving the link: EE %#x MHI status %#x events %u\n",
	    ee, rd(bar, 0x48), mhi.events);
	if (ee != 2 && ee != 4) { return 0; }
	wr(bar + 0x38, 2u << 8);
	mhi_write_address(mhi.channel_db + 127 * 8, 1);
	mhi.m0_seen = false;
	for (unsigned i = 0; i < 500; i++) {
		if (!mhi_events()) { break; }
		if (mhi.m0_seen) { break; }
		pause_us(1000);
	}
	(void)ipcr_stop_command(20);
	(void)ipcr_stop_command(21);
	ipcr.tx_write = 0; ipcr.tx_read = 0; ipcr.rx_write = 0; ipcr.rx_read = 0;
	ipcr.tx_packets = 0; ipcr.tx_completed = 0; ipcr.rx_packets = 0;
	ipcr.hellos = 0; ipcr.services = 0;
	ipcr.service_node = 0; ipcr.service_port = 0; ipcr.service_instance = 0;
	ipcr.tx_completed = 0;
	for (unsigned channel = 20; channel <= 21; channel++) {
		vm_offset_t context = dma_space.control + channel * 44;
		uint64_t base = WIFI_MHI_IOVA + (channel == 20 ? 0x3600 : 0x3800);
		wr(context, 1u | (2u << 8)); wr(context + 4, channel == 20 ? 1 : 2); wr(context + 8, 1);
		mhi_context_address(context, 12, base);
		mhi_context_address(context, 20, (channel == 20 ? 32u : mhi_rx_slots) * 16);
		mhi_context_address(context, 28, base); mhi_context_address(context, 36, base);
	}
	for (unsigned i = 0; i < mhi_rx_slots; i++) {
		volatile struct hakiospcie_mhi_element *tre = (void *)(dma_space.control + 0x3800 + i * 16);
		tre->pointer = WIFI_MHI_IOVA + MHI_IPCR_RX + i * MHI_IPCR_RX_MTU;
		tre->word0 = MHI_IPCR_RX_MTU; tre->word1 = (2u << 16) | (1u << 9);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (!ipcr_start_command(20) || !ipcr_start_command(21)) {
		hakiospcie_tl("QMI probe: the revive could not start the channels\n");
		return 0;
	}
	ipcr.rx_write = mhi_rx_slots - 1;
	mhi_context_address(dma_space.control + 21 * 44, 28,
	    WIFI_MHI_IOVA + 0x3800 + (mhi_rx_slots - 1) * 16);
	mhi_write_address(mhi.channel_db + 21 * 8,
	    WIFI_MHI_IOVA + 0x3800 + (mhi_rx_slots - 1) * 16);
	struct hakiospcie_qrtr_control hello = {2, {0}};
	if (!ipcr_qrtr_send(2, QRTR_CONTROL_PORT, 0xffffffffu, QRTR_CONTROL_PORT,
	    &hello, sizeof(hello))) {
		hakiospcie_tl("QMI probe: the revive could not send the hello\n");
		return 0;
	}
	bool ready = false;
	for (unsigned i = 0; i < 3000; i++) {
		if (!mhi_events()) { break; }
		if (ipcr.service_port && ipcr.rx_packets) { ready = true; break; }
		pause_us(1000);
	}
	hakiospcie_tl("QMI probe: the revive result rx %u hellos %u services %u WLFW %u "
	    "ch20 %u/%u ch21 %u/%u EE %#x MHI %#x\n",
	    ipcr.rx_packets, ipcr.hellos, ipcr.services, ipcr.service_port != 0,
	    rd(dma_space.control + 20 * 44, 32), rd(dma_space.control + 20 * 44, 36),
	    rd(dma_space.control + 21 * 44, 32), rd(dma_space.control + 21 * 44, 36),
	    rd(bar, 0x128), rd(bar, 0x48));
	return ready ? 1 : 0;
}

static bool ipcr_probe(unsigned step) {
    if (!mhi.mission_seen || (rd(bar, 0x128) != 2 && rd(bar, 0x128) != 4)) { return false; }
    for (unsigned channel = 20; channel <= 21; channel++) {
        vm_offset_t context = dma_space.control + channel * 44;
        uint64_t base = WIFI_MHI_IOVA + (channel == 20 ? 0x3600 : 0x3800);
        wr(context, 1u | (2u << 8)); wr(context + 4, channel == 20 ? 1 : 2); wr(context + 8, 1);
        mhi_context_address(context, 12, base); mhi_context_address(context, 20, (channel == 20 ? 32u : mhi_rx_slots) * 16);
        mhi_context_address(context, 28, base); mhi_context_address(context, 36, base);
    }
    for (unsigned i = 0; i < mhi_rx_slots; i++) {
        volatile struct hakiospcie_mhi_element *tre = (void *)(dma_space.control + 0x3800 + i * 16);
        tre->pointer = WIFI_MHI_IOVA + MHI_IPCR_RX + i * MHI_IPCR_RX_MTU;
        tre->word0 = MHI_IPCR_RX_MTU; tre->word1 = (2u << 16) | (1u << 9);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    ipcr.channels = true;
    if (!ipcr_start_command(20) || !ipcr_start_command(21)) { return false; }

    if (wifi_ctxdump) {
        for (unsigned c = 20; c <= 21; c++) {
            volatile uint32_t *ctx = (void *)(dma_space.control + c * 44);

            hakiospcie_tl("ctxdump early ch%u: %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x\n",
                          c, ctx[0], ctx[1], ctx[2], ctx[3], ctx[4], ctx[5],
                          ctx[6], ctx[7], ctx[8], ctx[9], ctx[10]);
        }
    }
    ipcr.rx_write = mhi_rx_slots - 1;
    mhi_context_address(dma_space.control + 21 * 44, 28,
        WIFI_MHI_IOVA + 0x3800 + (mhi_rx_slots - 1) * 16);
    mhi_write_address(mhi.channel_db + 21 * 8,
        WIFI_MHI_IOVA + 0x3800 + (mhi_rx_slots - 1) * 16);
    struct hakiospcie_qrtr_control hello = {2, {0}};
    if (!ipcr_qrtr_send(2, QRTR_CONTROL_PORT, 0xffffffffu, QRTR_CONTROL_PORT, &hello, sizeof(hello))) { return false; }
    bool ready = false;
    for (unsigned i = 0; i < 5000; i++) {
        if (!mhi_events()) { return false; }
        if (ipcr.service_port && ipcr.tx_completed && ipcr.rx_packets) { ready = true; break; }
        pause_us(1000);
    }
    hakiospcie_tl("wifi-pcie: IPCR result tx %u completed %u rx %u hellos %u services %u WLFW %u instance %u FSR %#x global %#x\n",
        ipcr.tx_packets, ipcr.tx_completed, ipcr.rx_packets, ipcr.hellos, ipcr.services,
        ipcr.service_port != 0, ipcr.service_instance, rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    if (!ready || !mhi_dma_ok()) { return false; }
    hakiospcie_tl("wifi-pcie: stage 20 IPCR channels 20/21 active; QRTR bidirectional and WLFW service found\n");
    if (step == 20 || step >= 22) { return true; }
    /* WLFW requires the client registration and host capabilities before a
     * target capability query. Subscribe to the PCIe memory handshake. */
    static const uint8_t registration[] = {
        0x15,4,0, 0x4c,0x45,0x4e,0x4b, /* kernel client */
        0x16,1,0,1, 0x17,1,0,1, 0x18,1,0,1, 0x1b,1,0,1
    };
    /* The vendor stack tells the radio which host addresses are its own before
     * it asks for memory: the SMMU window as a ddr_range (tlv 0x1f, one entry of
     * start and size) and the wake MSI it may raise (tlv 0x11).  Without the
     * window the radio is handed addresses it has no way to place. */
    static const uint8_t host[] = {
        0x10,4,0,1,0,0,0, /* one client */
        0x11,4,0, 0x00,0x08,0x00,0x00, /* wake MSI base data 0x800 */
        0x14,1,0,1, /* board data */
        0x16,1,0,1, 0x17,1,0,1, /* original M3 image/cache */
        0x1a,1,0,0, /* calibration not yet done */
        /* HAKIOS: ddr_range is a STATIC_ARRAY of three in the vendor IDL
         * (wlan_firmware_service_v01.h), so the tlv carries 48 bytes even when
         * only the first range is used. */
        0x1f,48,0, /* the host window: the 45 MB radio window we map */
        0x00,0x00,0x00,0xa6, 0x00,0x00,0x00,0x00,
        0x00,0x00,0xd0,0x02, 0x00,0x00,0x00,0x00,  /* 0x02d00000 = 45 MB */
        0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
        0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
        0x20,4,0,1,0,0,0  /* host_build_type: primary (1) */
    };
    if (!ipcr_qmi_request(0x20, registration, sizeof(registration)) ||
        !ipcr_qmi_request(0x34, host, sizeof(host))) { return false; }
    for (unsigned i = 0; i < 2000 && !ipcr.memory_count && !ipcr.memory_ready; i++) {
        if (!mhi_events()) { return false; }
        pause_us(1000);
    }
    if (ipcr.memory_count) {
        /* HAKIOS: the authoritative IDL is cnss2's wlan_firmware_service_v01.h:
         * wlfw_mem_seg_resp_s_v01 is addr, size, type, restore (17 bytes), and
         * the vendor leaves restore at 0. */
        uint8_t response[4 + 17 * 8] = {1, 0, 0, 0};
        if (ipcr.memory_count > 8) { return false; }
        unsigned length = 1 + 17 * ipcr.memory_count;
        response[1] = length; response[2] = length >> 8; response[3] = ipcr.memory_count;
        for (unsigned i = 0; i < ipcr.memory_count; i++) {
            vm_offset_t memory = 0;
            if (ipcr.memory[i].configs || (ipcr.memory[i].type != 1 && ipcr.memory[i].type != 4) ||
                !dma_allocate(ipcr.memory[i].size, false, &memory, &ipcr.memory[i].address)) { return false; }
            /* HAKIOS A/B: the vendor's radio is given the physical address of its
             * reserved pool, not an IOVA; try ours the same way. */
            memcpy(response + 4 + 17 * i, &memory, 8);
            memcpy(response + 12 + 17 * i, &ipcr.memory[i].size, 4);
            memcpy(response + 16 + 17 * i, &ipcr.memory[i].type, 4);
            response[20 + 17 * i] = 0;
        }
        if (!ipcr_qmi_request(0x36, response, length + 3)) { return false; }
        for (unsigned i = 0; i < 10000 && !ipcr.memory_ready; i++) {
            if (!mhi_events()) { return false; }
            pause_us(1000);
        }
        if (!ipcr.memory_ready) { return false; }
    }
    if (!ipcr_qmi_request(0x24, NULL, 0)) { return false; }
    hakiospcie_tl("wifi-pcie: QMI result response %u success %u tx_completed %u rx %u FSR %#x global %#x\n",
        ipcr.capability_seen, ipcr.capability_ok, ipcr.tx_completed, ipcr.rx_packets,
        rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    if (!ipcr.capability_seen || !ipcr.capability_ok || !mhi_dma_ok()) { return false; }
    hakiospcie_tl("wifi-pcie: stage 21 WLFW capability request/response successful over QMI; no SMMU fault\n");
    for (unsigned n = 0; n < 8; n++) {
        unsigned before = ipcr.capability_count;
        if (!ipcr_qmi_request(0x24, NULL, 0)) {
            hakiospcie_tl("QMI probe: ping %u could not be sent\n", n);
            break;
        }
        for (unsigned i = 0; i < 3000 && ipcr.capability_count == before; i++) {
            if (!mhi_events()) { break; }
            pause_us(1000);
        }
        hakiospcie_tl("QMI probe: ping %u answered %u (count %u, rx %u)\n", n,
            ipcr.capability_count != before, ipcr.capability_count, ipcr.rx_packets);
        if (ipcr.capability_count == before) { break; }
    }
    return true;
}

