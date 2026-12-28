/* Part of hakios.wifi_pcie.c: PCIe PHY init, SMMU address space, DMA windows and firmware probe (included in order). */
/* SM8350 QMP PCIe v3: board DT revision 21101, not the generic 10100 table.
 * Only non-unique controller initialization constants; no radio calibration. */
static const struct { unsigned offset; uint32_t value; } hakiospcie_pcie_phy[] = {
    {0x0240, 0x03},
    {0x0094, 0x08},
    {0x0154, 0x34},
    {0x016c, 0x08},
    {0x0058, 0x0f},
    {0x00a4, 0x42},
    {0x0110, 0x24},
    {0x011c, 0x03},
    {0x0118, 0xb4},
    {0x010c, 0x02},
    {0x01bc, 0x11},
    {0x00bc, 0x82},
    {0x00d4, 0x03},
    {0x00d0, 0x55},
    {0x00cc, 0x55},
    {0x00b0, 0x1a},
    {0x00ac, 0x0a},
    {0x00c4, 0x68},
    {0x00e0, 0x02},
    {0x00dc, 0xaa},
    {0x00d8, 0xab},
    {0x00b8, 0x34},
    {0x00b4, 0x14},
    {0x0158, 0x01},
    {0x0074, 0x06},
    {0x007c, 0x16},
    {0x0084, 0x36},
    {0x0078, 0x06},
    {0x0080, 0x16},
    {0x0088, 0x36},
    {0x01b0, 0x1e},
    {0x01ac, 0xca},
    {0x01b8, 0x18},
    {0x01b4, 0xa2},
    {0x0050, 0x07},
    {0x0010, 0x01},
    {0x001c, 0x31},
    {0x0020, 0x01},
    {0x0024, 0xde},
    {0x0028, 0x07},
    {0x0030, 0x4c},
    {0x0034, 0x06},
    {0x0ee4, 0x20},
    {0x0e84, 0x75},
    {0x0e90, 0x3f},
    {0x115c, 0x7f},
    {0x1160, 0xff},
    {0x1164, 0xbf},
    {0x1168, 0x3f},
    {0x116c, 0xd8},
    {0x1170, 0xdc},
    {0x1174, 0xdc},
    {0x1178, 0x5c},
    {0x117c, 0x34},
    {0x1180, 0xa6},
    {0x1190, 0x34},
    {0x10d8, 0x07},
    {0x0e3c, 0x1d},
    {0x0e40, 0x0c},
    {0x10dc, 0x00},
    {0x104c, 0x08},
    {0x1050, 0x08},
    {0x1044, 0xf0},
    {0x11a4, 0x38},
    {0x10cc, 0xf0},
    {0x0694, 0x00},
    {0x0654, 0x00},
    {0x06a8, 0x0f},
    {0x0048, 0x90},
    {0x0620, 0xc1},
    {0x0388, 0x77},
    {0x0398, 0x0b},
    {0x02dc, 0x05},
    {0x0200, 0x00},
    {0x0244, 0x03},
};
/* CRC-8, polynomial 0x07, over the requester ID in network byte order. */
static uint8_t requester_hash(uint16_t requester) {
    uint8_t crc = 0;
    for (unsigned byte = 0; byte < 2; byte++) {
        crc ^= (requester >> (byte == 0 ? 8 : 0)) & 255;
        for (unsigned bit = 0; bit < 8; bit++) {
            crc = (crc << 1) ^ ((crc & 0x80) ? 0x07 : 0);
        }
    }
    return crc;
}
static bool route_endpoint(void) {
    if ((rd(config, 4) | rd(dbi, 4)) & 4) { return false; }
    unsigned hash = requester_hash(0x0100);
    if (!hash) { return false; } /* root BDF zero occupies hash zero */
    sid_cfg_old = rd(parf, 0x2c00);
    for (unsigned i = 0; i < 256; i++) { sid_table_old[i] = rd(parf, 0x2000 + 4 * i); }
    sid_saved = true;
    /* This root was reset and has just one endpoint, still unable to master. */
    for (unsigned i = 0; i < 256; i++) { wr(parf + 0x2000 + 4 * i, 0); }
    wr(parf + 0x2000 + 4 * hash, 0x01000100); /* BDF 01:00.0 -> relative SID 1 */
    wr(parf + 0x2c00, sid_cfg_old & ~1u);
    for (unsigned i = 0; i < 256; i++) {
        if (rd(parf, 0x2000 + 4 * i) != (i == hash ? 0x01000100u : 0)) { return false; }
    }
    if (rd(parf, 0x2c00) & 1) { return false; }
    hakiospcie_tl("wifi-pcie: stage 14 BDF 0x100 -> SID 0x1c01 hash %#x table verified; bus master disabled\n", hash);
    return true;
}

/* A privately owned stage-1 address space, with no identity mapping or
 * firmware-owned context. The first probe leaves PCI bus mastering
 * off. IDR0.ATOSNS means standard translation requests are NOT supported;
 * software table validation is kept distinct from a real endpoint DMA test. */
#define WIFI_DMA_IOVA 0xa0004000ull
#define WIFI_DMA_SIZE 0x80000u
#define WIFI_PHYS_MASK 0x0000fffffffff000ull
#define WIFI_FSR_FAULT 0xc00001feu /* excludes read-only translation-format bits [10:9] */
#define WIFI_MHI_IOVA 0xa0200000ull
#define WIFI_MHI_SIZE (8u * 1024 * 1024)
/* Everything handed out for rings and buffers starts here. The radio's two
 * windows are the first slices of this pool, at the addresses stock CNSS hands
 * them: its DDR heap at 0xa1000000 and its calibration memory at 0xa1600000.
 * Only pool allocations are held below WIFI_DATA_LIMIT; a caller that names its
 * own address, as the radio's two windows do, may sit anywhere this address
 * space reaches, which is why the ceiling is not applied to those.
 */
#define WIFI_ALLOC_IOVA 0xa1000000ull
#define WIFI_DATA_LIMIT 0xb0000000ull
#define WIFI_RADIO_POOL_SIZE 47185920u
#define WIFI_MHI_RESERVE_SIZE 0x00800000ull
/* Page 0 is the level-1 table; page 1 is the level-2 table for the 0x80000000
 * gigabyte that holds the transport, the MHI arena and the pool; page 2 is the
 * transport leaf and pages 3-6 the four MHI leaves; page 7 is the level-2
 * table for the 0xc0000000 gigabyte, where the radio's own windows are; pages
 * 8-127 are spare leaves, one per 2 MB slot, handed out as slots are used.
 * 120 leaves is 240 MB of ring and buffer address space.
 */
#define WIFI_L2_HIGH_GB 3u
#define WIFI_L2_HIGH_PAGE 7u
#define WIFI_LEAF_FIRST 8u
/* Page-number ceilings tried for the two host-memory windows, smallest first: 0x40000 is
 * 4 GB if the kernel counts 16 KB pages, 0x100000 is 4 GB if it counts 4 KB ones. The radio
 * is the only reader of these pages, so a failed attempt costs nothing. */
static const unsigned wifi_window_ceilings[] = { 0x40000u, 0x100000u, 0x400000u };
#define WIFI_TABLE_PAGES (WIFI_LEAF_FIRST + 120u)
#define WIFI_TABLE_SIZE (WIFI_TABLE_PAGES * 4096)
static const unsigned dma_cb_offsets[] = {0, 0x10, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x38, 0x3c};
static struct {
    vm_offset_t mmio, cb, tables, data, extra, control;
    unsigned match, context;
    uint32_t smr, s2cr, cbar, cba2r, cb_old[9];
    bool owned, retain_pages;
    unsigned allocation_count;
    uint64_t next_iova;
    uint64_t extra_physical;
    unsigned leaf_next;
    struct { vm_offset_t cached, uncached; unsigned size; uint64_t iova, physical; bool coherent; } allocations[32];
} dma_space;

static uint64_t
mhi_extra_pa(vm_offset_t address)
{
    return dma_space.extra_physical != 0 ? dma_space.extra_physical + (address - dma_space.extra) : kvtophys(address);
}

static void scan_radio_words(unsigned limit);

static void dma_flush(vm_offset_t start, unsigned size) {
    for (vm_offset_t line = start; line < start + size; line += 64) {
        __asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
static bool dma_tlb_sync(void) {
    wr(dma_space.cb + 0x610, dma_space.context);
    wr(dma_space.cb + 0x7f0, 0);
    return wait_mask(dma_space.cb, 0x7f4, 1, 0);
}
static unsigned wifi_rddm = 1;
#define WIFI_RDDM_VECTORS 9u
#define WIFI_RDDM_SEGMENT_SIZE 0x80000u
#define WIFI_RDDM_LAST_SIZE 0x20000u
#define WIFI_RDDM_IOVA 0xa5000000ull
static unsigned wifi_rddm_vec = 1;
static unsigned wifi_rddm_etb;
static vm_offset_t rddm_memory;
static uint64_t rddm_iova;
static unsigned rddm_size;
static vm_offset_t rddm_vec_memory[WIFI_RDDM_VECTORS];
static uint64_t rddm_vec_iova[WIFI_RDDM_VECTORS];
static unsigned rddm_vec_count;
static bool rddm_vec_ready;
static void dma_restore(void) {
    if (dma_space.retain_pages) { return; }
    wifi_dma_ready = false;
    wifi_memory_reserved = false;
    if (dma_space.owned) {
        lck_mtx_lock(&hakios_smmu_lock);
        /* Keep the stream faulting while its context is dismantled. */
        wr(dma_space.mmio + 0xc00 + 4 * dma_space.match, 2u << 16);
        wr(dma_space.cb, 0);
        if (!dma_tlb_sync()) {
            dma_space.retain_pages = true;
            lck_mtx_unlock(&hakios_smmu_lock);
            hakiospcie_tl("wifi-pcie: DMA cleanup failed; tables retained with endpoint reset\n");
            return;
        }
        if (rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT) { wr(dma_space.cb + 0x58, rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT); }
        for (unsigned i = 1; i < 9; i++) { wr(dma_space.cb + dma_cb_offsets[i], dma_space.cb_old[i]); }
        wr(dma_space.mmio + 0x1000 + 4 * dma_space.context, dma_space.cbar);
        wr(dma_space.mmio + 0x1800 + 4 * dma_space.context, dma_space.cba2r);
        wr(dma_space.cb, dma_space.cb_old[0]);
        wr(dma_space.mmio + 0x800 + 4 * dma_space.match, dma_space.smr);
        wr(dma_space.mmio + 0xc00 + 4 * dma_space.match, dma_space.s2cr);
        uint32_t cbar_after = rd(dma_space.mmio, 0x1000 + 4 * dma_space.context);
        bool cbar_ok = cbar_after == dma_space.cbar;
        /* The hypervisor refuses a return to the unused stage-2 reset type.
         * Linux teardown also leaves CBAR: with no stream, SCTLR.M=0 and the
         * old TTBRs restored, this inactive stage-1 type owns no memory. */
        if (!cbar_ok && dma_space.cbar == 0 && cbar_after == 0x1f300 &&
            !(rd(dma_space.cb, 0) & 1) && !(dma_space.smr & (1u << 31))) {
            cbar_ok = true;
            hakiospcie_tl("wifi-pcie: inactive CBAR stage-1 type retained until reboot; stream invalid and context disabled\n");
        }
        bool restored = cbar_ok && rd(dma_space.mmio, 0x800 + 4 * dma_space.match) == dma_space.smr &&
            rd(dma_space.mmio, 0xc00 + 4 * dma_space.match) == dma_space.s2cr &&
            rd(dma_space.mmio, 0x1800 + 4 * dma_space.context) == dma_space.cba2r;
        for (unsigned i = 0; i < 9; i++) {
            uint32_t actual = rd(dma_space.cb, dma_cb_offsets[i]);
            if (actual != dma_space.cb_old[i]) {
                hakiospcie_tl("wifi-pcie: restore CB offset %#x expected %#x actual %#x\n", dma_cb_offsets[i], dma_space.cb_old[i], actual);
                restored = false;
            }
        }
        if (!restored) {
            hakiospcie_tl("wifi-pcie: restore globals SMR %#x/%#x S2CR %#x/%#x CBAR %#x/%#x CBA2R %#x/%#x (actual/old)\n",
                rd(dma_space.mmio, 0x800 + 4 * dma_space.match), dma_space.smr,
                rd(dma_space.mmio, 0xc00 + 4 * dma_space.match), dma_space.s2cr,
                rd(dma_space.mmio, 0x1000 + 4 * dma_space.context), dma_space.cbar,
                rd(dma_space.mmio, 0x1800 + 4 * dma_space.context), dma_space.cba2r);
        }
        dma_space.owned = false;
        lck_mtx_unlock(&hakios_smmu_lock);
        hakiospcie_tl("wifi-pcie: DMA context/stream release %s; translation registers restored after endpoint reset\n", restored ? "verified" : "failed");
        if (!restored) { dma_space.retain_pages = true; return; }
    }
    if (dma_space.control && !(wifi_full_restart || restart_keep)) { ml_io_unmap(dma_space.control, PAGE_SIZE); dma_space.control = 0; }
    unsigned kept = 0;
    for (unsigned i = 0; i < dma_space.allocation_count; i++) {
        if (wifi_keep_pool && radio_pool_iova &&
            dma_space.allocations[i].iova == radio_pool_iova) {
            dma_space.allocations[kept++] = dma_space.allocations[i];
            continue;
        }
        if (dma_space.allocations[i].uncached) { ml_io_unmap(dma_space.allocations[i].uncached, dma_space.allocations[i].size); }
        if (dma_space.allocations[i].cached) { kmem_free(kernel_map, dma_space.allocations[i].cached, dma_space.allocations[i].size); }
    }
    dma_space.allocation_count = kept;
    rddm_memory = 0; rddm_iova = 0; rddm_size = 0;
    memset(rddm_vec_memory, 0, sizeof(rddm_vec_memory));
    memset(rddm_vec_iova, 0, sizeof(rddm_vec_iova));
    rddm_vec_count = 0; rddm_vec_ready = false;
    if (kept) {
        hakiospcie_tl("wifi-pcie: the radio pool stays at %#llx across the re-attach\n",
            (unsigned long long)dma_space.allocations[0].iova);
    }
    if (dma_space.extra && !(wifi_full_restart || restart_keep)) {
        if (dma_space.extra_physical) { ml_io_unmap(dma_space.extra, round_page(WIFI_MHI_SIZE)); }
        else { kmem_free(kernel_map, dma_space.extra, round_page(WIFI_MHI_SIZE)); }
        dma_space.extra = 0; dma_space.extra_physical = 0;
    } else if (dma_space.extra) {
        hakiospcie_tl("wifi-pcie: MHI arena kept for the re-attach at %#llx\n", mhi_extra_pa(dma_space.extra));
    }
    if (dma_space.tables) { kmem_free(kernel_map, dma_space.tables, round_page(WIFI_TABLE_SIZE)); dma_space.tables = 0; }
    if (dma_space.data) { kmem_free(kernel_map, dma_space.data, round_page(WIFI_DMA_SIZE)); dma_space.data = 0; }
}
static bool dma_translate(uint64_t address, uint64_t *result) {
    wr64(dma_space.cb + 0x800, address);
    if (!wait_mask(dma_space.cb, 0x8f0, 1, 0)) { return false; }
    *result = rd64(dma_space.cb + 0x50);
    return true;
}
/* Table pages come from one allocation but are not physically contiguous, so a
 * physical address found in an entry is mapped back to the page it came from
 * by comparison, never by arithmetic on the physical difference. Anything that
 * does not name a page of our own table fails, which is what makes an unmapped
 * guard address an answer rather than a guess. */
static int dma_table_page(uint64_t physical) {
    if (!physical) { return -1; }
    for (unsigned page = 0; page < WIFI_TABLE_PAGES; page++) {
        if (kvtophys(dma_space.tables + page * 4096) == physical) { return (int)page; }
    }
    return -1;
}
static uint64_t *dma_l2(uint64_t address) {
    if (!dma_space.tables || address >> 39) { return NULL; }
    uint64_t *l1 = (void *)dma_space.tables;
    uint64_t entry = l1[(address >> 30) & 511];
    if ((entry & 3) != 3) { return NULL; }
    int page = dma_table_page(entry & WIFI_PHYS_MASK);
    if (page < 0) { return NULL; }
    return (void *)(dma_space.tables + page * 4096);
}
static bool dma_walk(uint64_t address, uint64_t *physical) {
    uint64_t *l2 = dma_l2(address);
    if (!l2) { return false; }
    uint64_t entry = l2[(address >> 21) & 511];
    if ((entry & 3) != 3) { return false; }
    int page = dma_table_page(entry & WIFI_PHYS_MASK);
    if (page < 0) { return false; }
    uint64_t pte = ((uint64_t *)(dma_space.tables + page * 4096))[(address >> 12) & 511];
    if ((pte & 3) != 3) { return false; }
    *physical = (pte & WIFI_PHYS_MASK) | (address & 4095);
    return true;
}
/* The leaf page for the 2 MB slot that holds address: the one already
 * published there when it is ours (two allocations can share a slot, because a
 * pool allocation may start on the page after the previous one), otherwise a
 * fresh one from the spare pages. An entry that is not one of our pages is
 * refused rather than overwritten. */
static uint64_t *dma_leaf(uint64_t address) {
    uint64_t *l2 = dma_l2(address);
    if (!l2) { return NULL; }
    unsigned index = (address >> 21) & 511;
    if (l2[index]) {
        if ((l2[index] & 3) != 3) { return NULL; }
        int page = dma_table_page(l2[index] & WIFI_PHYS_MASK);
        if (page < (int)WIFI_LEAF_FIRST || page >= (int)WIFI_TABLE_PAGES) { return NULL; }
        return (void *)(dma_space.tables + page * 4096);
    }
    if (dma_space.leaf_next >= WIFI_TABLE_PAGES) { return NULL; }
    vm_offset_t leaf = dma_space.tables + dma_space.leaf_next++ * 4096;
    l2[index] = kvtophys(leaf) | 3;
    return (void *)leaf;
}
/* Only allocated pages are published, separated by a native-page guard. The
 * mapping stays owned until endpoint reset; a failure never frees live DMA.
 * Every refusal names the step it stopped at: a bare no costs a phone cycle. */
static bool dma_allocate_at(unsigned requested, bool coherent, uint64_t at, vm_offset_t *memory, uint64_t *address) {
    if (!dma_space.owned || !requested || requested > 64u * 1024 * 1024 ||
        dma_space.allocation_count == 32) {
        hakiospcie_tl("QMI probe: DMA allocation refused: %s\n",
            !dma_space.owned ? "the address space is not owned" : !requested ? "nothing was asked for" :
            requested > 64u * 1024 * 1024 ? "more than 64 MB was asked for" : "all 32 slots are used");
        return false;
    }
    unsigned size = round_page(requested);
    uint64_t iova = at ? at : (dma_space.next_iova ? dma_space.next_iova : WIFI_ALLOC_IOVA);
    if ((iova >> 39) || (!at && iova > WIFI_DATA_LIMIT - size - PAGE_SIZE)) {
        hakiospcie_tl("QMI probe: DMA allocation refused: %#llx + %u bytes is outside the window\n", iova, size);
        return false;
    }
    vm_offset_t cached = 0, uncached = 0;
    kern_return_t result = KERN_FAILURE;
    uint64_t physical_base = 0;
    if (!coherent) {
        result = kmem_alloc(kernel_map, &cached, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
    } else if (!physical_base && at) {
        for (unsigned attempt = 0; attempt < 3; attempt++) {
            result = kmem_alloc_contig(kernel_map, &cached, size, 0, wifi_window_ceilings[attempt], 0,
                KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
            if (result == KERN_SUCCESS) {
                hakiospcie_tl("QMI probe: the window at %#llx took ceiling %#x on attempt %u\n",
                    iova, wifi_window_ceilings[attempt], attempt);
                break;
            }
        }
    } else if (!physical_base) {
        for (unsigned attempt = 0; attempt < 4; attempt++) {
            ppnum_t ceiling = attempt < 3 ? wifi_window_ceilings[attempt] : 0;
            result = kmem_alloc_contig(kernel_map, &cached, size, 0, ceiling, 0,
                KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
            if (result == KERN_SUCCESS) {
                hakiospcie_tl("QMI probe: the pool memory for %#llx took ceiling %#x on attempt %u\n",
                    iova, ceiling, attempt);
                break;
            }
        }
    }
    if (result != KERN_SUCCESS) {
        hakiospcie_tl("QMI probe: DMA allocation refused: %u bytes of memory could not be had\n", size);
        return false;
    }
    unsigned allocation = dma_space.allocation_count++;
    dma_space.allocations[allocation].cached = cached;
    dma_space.allocations[allocation].size = size;
    dma_space.allocations[allocation].iova = iova;
    dma_space.allocations[allocation].physical = physical_base;
    dma_space.allocations[allocation].coherent = coherent;
    if (!at) { dma_space.next_iova = iova + size + PAGE_SIZE; }
    hakiospcie_tl("QMI probe: DMA allocation %u: %u bytes asked, %u mapped, at %#llx\n",
        allocation, requested, size, iova);
    hakiospcie_tl("QMI probe: DMA allocation %u: its memory is at %#llx, %u bytes\n",
        allocation, (unsigned long long)(physical_base != 0 ? physical_base : kvtophys(cached)), size);
    if (cached) { dma_flush(cached, size); }
    if (coherent && !physical_base) {
        uncached = ml_io_map_unmappable(kvtophys(cached), size, VM_WIMG_WCOMB);
        if (!uncached) {
            hakiospcie_tl("QMI probe: DMA allocation %u refused: it has no uncached alias\n", allocation);
            return false;
        }
        dma_space.allocations[allocation].uncached = uncached;
    }
    const char *why = NULL;
    lck_mtx_lock(&hakios_smmu_lock);
    for (unsigned offset = 0; !why && offset < size; offset += 4096) {
        uint64_t iova_page = iova + offset;
        uint64_t physical = physical_base != 0 ? physical_base + offset : kvtophys(cached + offset);
        uint64_t *leaf = dma_leaf(iova_page);
        if (!leaf) { why = "no leaf page is left for its 2 MB slot"; break; }
        if (!physical || physical >> 36 || physical & 4095) { why = "its memory is not 36-bit addressable"; break; }
        if (coherent && physical_base == 0 && physical != kvtophys(cached) + offset) { why = "its memory is not physically contiguous"; break; }
        if (leaf[(iova_page >> 12) & 511]) { why = "its 4 KB entry is already in use"; break; }
        leaf[(iova_page >> 12) & 511] = physical | 3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) |
            (1ull << 11) | (1ull << 53) | (1ull << 54);
    }
    dma_flush(dma_space.tables, WIFI_TABLE_SIZE);
    if (!why && !dma_tlb_sync()) { why = "the table invalidation never completed"; }
    lck_mtx_unlock(&hakios_smmu_lock);
    for (unsigned offset = 0; !why && offset < size; offset += 4096) {
        uint64_t physical = 0;
        uint64_t expected = physical_base != 0 ? physical_base + offset : kvtophys(cached + offset);
        if (!dma_walk(iova + offset, &physical) || physical != expected) {
            why = "the table did not read back what was written";
        }
    }
    if (!why) {
        uint64_t unused = 0;
        if (dma_walk(iova - 4096, &unused)) { why = "the guard page below it is mapped"; }
        else if (dma_walk(iova + size, &unused)) { why = "the guard page above it is mapped"; }
    }
    if (why) {
        hakiospcie_tl("QMI probe: DMA allocation %u refused: %s (at %#llx, %u bytes)\n",
            allocation, why, iova, size);
        return false;
    }
    *memory = coherent ? uncached : cached; *address = iova;
    hakiospcie_tl("wifi-pcie: owned DMA allocation %u requested %u mapped %u pages %u guards verified\n",
        allocation, requested, size, size / 4096);
    return true;
}
static bool dma_map_allocation(unsigned allocation) {
    if (!dma_space.owned || allocation >= dma_space.allocation_count) { return false; }
    vm_offset_t cached = dma_space.allocations[allocation].cached;
    vm_offset_t uncached = dma_space.allocations[allocation].uncached;
    unsigned size = dma_space.allocations[allocation].size;
    uint64_t iova = dma_space.allocations[allocation].iova;
    uint64_t physical_base = dma_space.allocations[allocation].physical;
    bool coherent = dma_space.allocations[allocation].coherent;
    const char *why = NULL;

    lck_mtx_lock(&hakios_smmu_lock);
    for (unsigned offset = 0; !why && offset < size; offset += 4096) {
        uint64_t physical = physical_base != 0 ? physical_base + offset : kvtophys(cached + offset);
        uint64_t *leaf = dma_leaf(iova + offset);
        if (!leaf) { why = "no leaf page is left"; break; }
        if (!physical || physical >> 36 || physical & 4095) { why = "its memory is not 36-bit addressable"; break; }
        if (coherent && physical_base == 0 && physical != kvtophys(cached) + offset) { why = "its memory is not physically contiguous"; break; }
        if (leaf[((iova + offset) >> 12) & 511]) { why = "its 4 KB entry is already in use"; break; }
        leaf[((iova + offset) >> 12) & 511] = physical | 3ull | (1ull << 6) | (2ull << 8) |
            (1ull << 10) | (1ull << 11) | (1ull << 53) | (1ull << 54);
    }
    dma_flush(dma_space.tables, WIFI_TABLE_SIZE);
    if (!why && !dma_tlb_sync()) { why = "the table invalidation never completed"; }
    lck_mtx_unlock(&hakios_smmu_lock);
    for (unsigned offset = 0; !why && offset < size; offset += 4096) {
        uint64_t physical = 0;
        uint64_t expected = physical_base != 0 ? physical_base + offset : kvtophys(cached + offset);
        if (!dma_walk(iova + offset, &physical) || physical != expected) {
            why = "the table did not read back what was written";
        }
    }
    if (!why && coherent && !uncached) { why = "it has no uncached alias"; }
    if (why) {
        hakiospcie_tl("QMI probe: DMA allocation %u refused: %s\n", allocation, why);
        return false;
    }
    hakiospcie_tl("QMI probe: DMA allocation %u remapped: %u bytes at %#llx\n",
        allocation, size, (unsigned long long)iova);
    return true;
}

static bool dma_allocate(unsigned requested, bool coherent, vm_offset_t *memory, uint64_t *address) {
    return dma_allocate_at(requested, coherent, 0, memory, address);
}
/* The radio raises an interrupt by writing the number of an SPI to the GIC (stock lahaina-pcie.dtsi pcie0_msi: 0x17a10040, SPI
 * 768..799 = INTID 800..831). The register is shown to the radio as a device's page (MAIR entry 2) in its address space, as the
 * OnePlus 9 port does (drivers/board/wifi.c hakios_wifi_radio_msi). Vectors 0..27 are the copy engines' and the data path's, whose
 * rings carry address and number themselves; 28..31 are MHI's event rings, sent by the PCI function's MSI capability. */
#define WIFI_MSI_REGISTER 0x17a10040ull
#define WIFI_MSI_INTID 800u
#define WIFI_MSI_MHI 28u
static uint64_t radio_msi_page;
static uint64_t radio_msi_address(void) {
    if (radio_msi_page) { return radio_msi_page + (WIFI_MSI_REGISTER & 4095); }
    if (!dma_space.owned) { return 0; }
    uint64_t iova = dma_space.next_iova ? dma_space.next_iova : WIFI_ALLOC_IOVA;
    if (iova > WIFI_DATA_LIMIT - 2 * PAGE_SIZE) { return 0; }
    lck_mtx_lock(&hakios_smmu_lock);
    uint64_t *leaf = dma_leaf(iova);
    bool ok = leaf && !leaf[(iova >> 12) & 511];
    if (ok) {
        leaf[(iova >> 12) & 511] = (WIFI_MSI_REGISTER & ~4095ull) | 3ull | (2ull << 2) | (1ull << 6) | (2ull << 8) |
            (1ull << 10) | (1ull << 11) | (1ull << 53) | (1ull << 54);
        dma_space.next_iova = iova + 2 * PAGE_SIZE;
        dma_flush(dma_space.tables, WIFI_TABLE_SIZE);
        ok = dma_tlb_sync();
    }
    lck_mtx_unlock(&hakios_smmu_lock);
    if (!ok) { hakiospcie_tl("wifi-pcie: no place for the interrupt register in the radio's address space\n"); return 0; }
    radio_msi_page = iova;
    hakiospcie_tl("wifi-pcie: the radio raises its interrupts at %#llx\n", iova + (WIFI_MSI_REGISTER & 4095));
    return iova + (WIFI_MSI_REGISTER & 4095);
}
bool hakios_wifi_radio_msi(unsigned long long *address, uint32_t *data, uint32_t *first_spi) {
    *address = radio_msi_address();
    *data = *first_spi = WIFI_MSI_INTID;
    return *address != 0;
}

/* The radio cannot be given memory above its own reach.  On this board the
 * loader hands the kernel a window that starts at 0xf4000000, so the whole
 * first four gigabytes is a 192 MB strip; measure what is left of it before the
 * driver asks for its own buffers. */
extern unsigned int vm_page_free_count;

static void dma_low_probe(void) {
	static const unsigned sizes[] = { 1u << 20, 2u << 20, 4u << 20, 6160384u, 8u << 20 };
	hakiospcie_tl("wifi-pcie: low memory: %u pages free\n", vm_page_free_count);
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		vm_offset_t got = 0;
		kern_return_t r = kmem_alloc_contig(kernel_map, &got, sizes[i], 0, 0x40000u, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (r != KERN_SUCCESS) {
			hakiospcie_tl("wifi-pcie: low memory: %u bytes below 4 GB no\n", sizes[i]);
			continue;
		}
		hakiospcie_tl("wifi-pcie: low memory: %u bytes below 4 GB yes, at %#llx\n",
		    sizes[i], kvtophys(got));
		kmem_free(kernel_map, got, sizes[i]);
	}
}

static bool dma_prepare(bool extended) {
    dma_low_probe();
    if ((rd(config, 4) | rd(dbi, 4)) & 4) {
        hakiospcie_tl("wifi-pcie: dma_prepare refused: bus master %#x/%#x\n", rd(config, 4), rd(dbi, 4));
        return false; }
    dma_space.mmio = ml_io_map_unmappable(0x15000000, 0x100000, VM_WIMG_IO);
    if (!dma_space.mmio) { hakiospcie_tl("wifi-pcie: dma_prepare refused: no SMMU mapping\n"); return false; }
    uint32_t scr = rd(dma_space.mmio, 0), id0 = rd(dma_space.mmio, 0x20), id1 = rd(dma_space.mmio, 0x24);
    unsigned matches = id0 & 255, contexts = id1 & 255, s2contexts = (id1 >> 16) & 255;
    /* This probe supports only the exact MMU-500 register geometry observed. */
    if ((scr & 9) || !(scr & (1u << 10)) || !(id0 & (1u << 30)) ||
        (id1 & 0xf0000000u) != 0x60000000u || matches > 255 || !matches || contexts > 128 || !contexts ||
        rd(dma_space.mmio, 0x48)) {
        hakiospcie_tl("wifi-pcie: dma_prepare refused: geometry scr %#x id0 %#x id1 %#x gfsr %#x\n",
            scr, id0, id1, rd(dma_space.mmio, 0x48));
        return false; }
    if (kmem_alloc(kernel_map, &dma_space.tables, round_page(WIFI_TABLE_SIZE), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
        VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
        kmem_alloc(kernel_map, &dma_space.data, round_page(WIFI_DMA_SIZE), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
        VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
        hakiospcie_tl("wifi-pcie: dma_prepare refused: tables %#lx data %#lx\n", (unsigned long)dma_space.tables, (unsigned long)dma_space.data);
        return false; }
    uint64_t *l1 = (void *)dma_space.tables, *l2 = (void *)(dma_space.tables + 4096), *l3 = (void *)(dma_space.tables + 8192);
    dma_space.leaf_next = WIFI_LEAF_FIRST;
    l1[WIFI_L2_HIGH_GB] = kvtophys((vm_offset_t)(dma_space.tables + WIFI_L2_HIGH_PAGE * 4096)) | 3;
    l1[(WIFI_DMA_IOVA >> 30) & 511] = kvtophys((vm_offset_t)l2) | 3;
    l2[(WIFI_DMA_IOVA >> 21) & 511] = kvtophys((vm_offset_t)l3) | 3;
    for (unsigned offset = 0; offset < WIFI_DMA_SIZE; offset += 4096) {
        uint64_t physical = kvtophys(dma_space.data + offset);
        if (!physical || physical >> 36 || physical & 4095) { return false; }
        l3[((WIFI_DMA_IOVA + offset) >> 12) & 511] = physical |
            3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) | (1ull << 11) | (1ull << 53) | (1ull << 54);
    }
    if (extended) {
        if (PAGE_SIZE != 16384) { return false; }
        /* The device only reaches this arena below 4 GB: when a re-attach
         * allocates it above 4 GB the MHI event ring reads back as zeroes and
         * the transport never reaches M0.  Retry until it lands low. */
        if (dma_space.extra && mhi_extra_pa(dma_space.extra) + WIFI_MHI_SIZE < 0x100000000ull) {
            hakiospcie_tl("wifi-pcie: reusing the MHI arena kept at %#llx\n", mhi_extra_pa(dma_space.extra));
        } else {
            dma_space.extra = 0;
            dma_space.extra_physical = 0;
            if (gPhysBase >= WIFI_MHI_RESERVE_SIZE) {
                dma_space.extra_physical = gPhysBase - WIFI_MHI_RESERVE_SIZE;
                dma_space.extra = ml_io_map_unmappable(dma_space.extra_physical, WIFI_MHI_SIZE, VM_WIMG_WCOMB);
                if (dma_space.extra) { memset((void *)dma_space.extra, 0, WIFI_MHI_SIZE); }
            }
            if (!dma_space.extra) {
                dma_space.extra_physical = 0;
                for (unsigned attempt = 0; attempt < 8; attempt++) {
                    vm_offset_t mem = 0;
                    if (kmem_alloc(kernel_map, &mem, round_page(WIFI_MHI_SIZE),
                        KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) { return false; }
                    uint64_t phys = kvtophys(mem);
                    if (phys && phys + WIFI_MHI_SIZE < 0x100000000ull) { dma_space.extra = mem; break; }
                    hakiospcie_tl("wifi-pcie: MHI arena landed above 4 GB at %#llx; retrying\n", phys);
                    kmem_free(kernel_map, mem, round_page(WIFI_MHI_SIZE));
                }
            }
            if (!dma_space.extra) { hakiospcie_tl("wifi-pcie: dma_prepare refused: no MHI arena below 4 GB\n"); return false; }
            hakiospcie_tl("wifi-pcie: MHI arena chosen at %#llx\n", mhi_extra_pa(dma_space.extra));
        }
        for (unsigned n = 0; n < 4; n++) {
            uint64_t *leaf = (void *)(dma_space.tables + (3 + n) * 4096);
            l2[((WIFI_MHI_IOVA >> 21) & 511) + n] = kvtophys((vm_offset_t)leaf) | 3;
            for (unsigned page = 0; page < 512; page++) {
                unsigned offset = n * 0x200000 + page * 4096;
                uint64_t physical = mhi_extra_pa(dma_space.extra + offset);
                if (!physical || physical >> 36 || physical & 4095) { return false; }
                leaf[page] = physical | 3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) |
                    (1ull << 11) | (1ull << 53) | (1ull << 54);
            }
        }
        /* Only the first native 16K page holds shared contexts/rings. After
         * this flush use its uncached alias exclusively until endpoint reset. */
        if (!dma_space.extra_physical) { dma_flush(dma_space.extra, WIFI_MHI_SIZE); }
        if (!dma_space.control) {
            dma_space.control = ml_io_map_unmappable(mhi_extra_pa(dma_space.extra), PAGE_SIZE, VM_WIMG_WCOMB);
        }
        if (!dma_space.control) { return false; }
        for (unsigned offset = 0; offset < WIFI_MHI_SIZE; offset += 4096) {
            uint64_t physical = 0;
            if (!dma_walk(WIFI_MHI_IOVA + offset, &physical) || physical != mhi_extra_pa(dma_space.extra + offset)) { return false; }
        }
        uint64_t unused = 0;
        if (dma_walk(WIFI_MHI_IOVA - 4096, &unused) || dma_walk(WIFI_MHI_IOVA + WIFI_MHI_SIZE, &unused)) { return false; }
        hakiospcie_tl("wifi-pcie: MHI DMA arena verified 2048 pages with outer guards; control uses uncached alias\n");
    }
    dma_flush(dma_space.tables, WIFI_TABLE_SIZE);
    dma_flush(dma_space.data, WIFI_DMA_SIZE);
    lck_mtx_lock(&hakios_smmu_lock);
    bool used[128] = {false}, collision = false;
    dma_space.match = matches; dma_space.context = contexts;
    for (unsigned i = 0; i < matches; i++) {
        uint32_t smr = rd(dma_space.mmio, 0x800 + 4 * i), s2cr = rd(dma_space.mmio, 0xc00 + 4 * i);
        if (!(smr & (1u << 31))) { if (dma_space.match == matches) { dma_space.match = i; } continue; }
        if (((smr ^ 0x1c01) & ~((smr >> 16) & 0x7fff) & 0x7fff) == 0) { collision = true; }
        if (((s2cr >> 16) & 3) == 0 && (s2cr & 255) < 128) { used[s2cr & 255] = true; }
    }
    for (unsigned i = s2contexts; i < contexts; i++) {
        vm_offset_t cb = dma_space.mmio + 0x80000 + 4096 * i;
        if (!used[i] && !(rd(cb, 0) & 1) && !(rd(cb, 0x58) & WIFI_FSR_FAULT)) { dma_space.context = i; dma_space.cb = cb; break; }
    }
    if (collision || dma_space.match == matches || dma_space.context == contexts) {
        hakiospcie_tl("wifi-pcie: SMMU claim refused: collision %d match %u/%u context %u/%u s2contexts %u\n",
            (int)collision, dma_space.match, matches, dma_space.context, contexts, s2contexts);
        lck_mtx_unlock(&hakios_smmu_lock); return false;
    }
    unsigned match = dma_space.match, context = dma_space.context;
    dma_space.smr = rd(dma_space.mmio, 0x800 + 4 * match); dma_space.s2cr = rd(dma_space.mmio, 0xc00 + 4 * match);
    dma_space.cbar = rd(dma_space.mmio, 0x1000 + 4 * context); dma_space.cba2r = rd(dma_space.mmio, 0x1800 + 4 * context);
    for (unsigned i = 0; i < 9; i++) { dma_space.cb_old[i] = rd(dma_space.cb, dma_cb_offsets[i]); }
    dma_space.owned = true; /* journal is complete before the first write */
    hakiospcie_tl("wifi-pcie: claiming SMMU match %u context %u for SID 0x1c01 only\n", match, context);
    wr(dma_space.cb, 0);
    wr(dma_space.mmio + 0x1800 + 4 * context, 1);
    wr(dma_space.mmio + 0x1000 + 4 * context, (1u << 16) | (3u << 8) | (15u << 12));
    wr(dma_space.cb + 0x10, 1u | (1u << 4) | (7u << 15));
    wr(dma_space.cb + 0x30, 25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
    uint64_t root = kvtophys(dma_space.tables) | ((uint64_t)context << 48);
    wr(dma_space.cb + 0x20, root); wr(dma_space.cb + 0x24, root >> 32);
    wr(dma_space.cb + 0x28, 0); wr(dma_space.cb + 0x2c, 0);
    wr(dma_space.cb + 0x38, 0xf404ff44); wr(dma_space.cb + 0x3c, 0);
    bool ok = dma_tlb_sync();
    if (ok) {
        wr(dma_space.cb, 0x1127);
        wr(dma_space.mmio + 0xc00 + 4 * match, context);
        wr(dma_space.mmio + 0x800 + 4 * match, 0x80001c01);
        ok = rd(dma_space.mmio, 0x800 + 4 * match) == 0x80001c01 &&
            (rd(dma_space.mmio, 0xc00 + 4 * match) & 0x300ff) == context &&
            (rd(dma_space.cb, 0) & 1) && rd(dma_space.cb, 0x20) == (uint32_t)root &&
            rd(dma_space.cb, 0x24) == (uint32_t)(root >> 32);
    }
    lck_mtx_unlock(&hakios_smmu_lock);
    hakiospcie_tl("wifi-pcie: SMMU readback SMR %#x S2CR %#x CBAR %#x CBA2R %#x SCTLR %#x TCR %#x TCR2 %#x TTBR %#x:%#x expected %#llx\n",
        rd(dma_space.mmio, 0x800 + 4 * match), rd(dma_space.mmio, 0xc00 + 4 * match),
        rd(dma_space.mmio, 0x1000 + 4 * context), rd(dma_space.mmio, 0x1800 + 4 * context),
        rd(dma_space.cb, 0), rd(dma_space.cb, 0x30), rd(dma_space.cb, 0x10),
        rd(dma_space.cb, 0x24), rd(dma_space.cb, 0x20), root);
    if (!ok) { return false; }
    unsigned verified = 0;
    for (unsigned offset = 0; offset < WIFI_DMA_SIZE; offset += 4096) {
        uint64_t translated = 0;
        if (!dma_walk(WIFI_DMA_IOVA + offset, &translated) || translated != kvtophys(dma_space.data + offset)) {
            hakiospcie_tl("wifi-pcie: table page %u failed\n", offset / 4096);
            return false;
        }
        verified++;
    }
    uint64_t before = 0, after = 0;
    if (dma_walk(WIFI_DMA_IOVA - 4096, &before) || dma_walk(WIFI_DMA_IOVA + WIFI_DMA_SIZE, &after)) { return false; }
    if (!(id0 & (1u << 26))) {
        for (unsigned offset = 0; offset < WIFI_DMA_SIZE; offset += 4096) {
            uint64_t translated = 0;
            if (!dma_translate(WIFI_DMA_IOVA + offset, &translated) || (translated & 1) ||
                (translated & WIFI_PHYS_MASK) != kvtophys(dma_space.data + offset)) { return false; }
        }
        if (!dma_translate(WIFI_DMA_IOVA - 4096, &before) || !dma_translate(WIFI_DMA_IOVA + WIFI_DMA_SIZE, &after) ||
            !(before & 1) || !(after & 1)) { return false; }
        hakiospcie_tl("wifi-pcie: optional ATOS hardware translation checks passed\n");
    } else {
        hakiospcie_tl("wifi-pcie: ATOS unsupported (IDR0.ATOSNS=1); table walk is software validation only\n");
    }
    hakiospcie_tl("wifi-pcie: SMMU pre-DMA raw FSR %#x global %#x\n", rd(dma_space.cb, 0x58), rd(dma_space.mmio, 0x48));
    if ((rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT) || rd(dma_space.mmio, 0x48)) { return false; }
    dma_space.next_iova = 0;
    for (unsigned i = 0; i < dma_space.allocation_count; i++) {
        if (!dma_map_allocation(i)) { return false; }
        uint64_t end = dma_space.allocations[i].iova + dma_space.allocations[i].size + PAGE_SIZE;
        if (end > dma_space.next_iova) { dma_space.next_iova = end; }
    }
    hakiospcie_tl("wifi-pcie: stage 15 SMMU configured; table walk verified %u pages and unmapped guards; bus master disabled\n", verified);
    return true;
}
static bool bhi_request(uint64_t address, unsigned size) {
    if (!dma_space.owned || rd(bar, 0x224) != 0x400c0110 || rd(bar, 0x28) != 0x100 ||
        rd(bar, 0x128) != 0 || (rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT) || rd(dma_space.mmio, 0x48)) { return false; }
    bus_master_was_enabled = true;
    change_dbi(4, rd(dbi, 4) | 6, true);
    wr16(config + 4, (rd(config, 4) & 0xffff) | 6);
    if (!(rd(config, 4) & 4) || !(rd(dbi, 4) & 4)) { return false; }
    wr(bar + 0x12c, 0);
    wr(bar + 0x10c, address >> 32); wr(bar + 0x108, address); wr(bar + 0x110, size);
    wr(bar + 0x118, 1);
    return true;
}
static bool dma_fault_probe(void) {
    /* No firmware is supplied: ask PBL to read an unmapped guard page, then
     * require a translation fault from this exact SID before any real image. */
    uint64_t guard = WIFI_DMA_IOVA + WIFI_DMA_SIZE;
    hakiospcie_tl("wifi-pcie: stage 16 requesting PBL read of unmapped guard %#llx, 4096 bytes; no firmware supplied\n", guard);
    if (!bhi_request(guard, 4096)) { return false; }
    for (unsigned i = 0; i < 2000; i++) {
        if ((rd(dma_space.cb, 0x58) & WIFI_FSR_FAULT) || rd(dma_space.mmio, 0x48)) { break; }
        pause_us(1000);
    }
    uint32_t fsr = rd(dma_space.cb, 0x58), global = rd(dma_space.mmio, 0x48);
    uint64_t far = rd64(dma_space.cb + 0x60);
    uint32_t sid = rd(dma_space.mmio, 0x1400 + 4 * dma_space.context) & 0xffff;
    hakiospcie_tl("wifi-pcie: DMA guard result FSR %#x FAR %#llx SID %#x global %#x BHI %#x EE %u\n",
        fsr, far, sid, global, rd(bar, 0x12c), rd(bar, 0x128));
    if (!(fsr & 2) || (far & ~4095ull) != guard || sid != 0x1c01 || global) { return false; }
    hakiospcie_tl("wifi-pcie: stage 16 endpoint DMA guard blocked by owned SMMU context; SID 0x1c01 confirmed\n");
    return true;
}
static uint32_t wifi_crc32(const uint8_t *data, unsigned count) {
    uint32_t crc = ~0u;
    for (unsigned i = 0; i < count; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++) { crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1))); }
    }
    return ~crc;
}
extern const uint8_t *hakios_image_file(const char *, const char *, uint64_t *, int *);
static bool firmware_probe(void) {
    uint64_t size = 0;
    const char *name = wifi_fw[0] ? wifi_fw : "amss.bin";
    const uint8_t *firmware = hakios_image_file("fw", name, &size, NULL);
    /*
     * The size and the checksum are this phone's own image, not the OnePlus 9's: the driver
     * arrived with the lemonade firmware's fingerprint (5,178,848 bytes, CRC 0xaf54a935) and
     * mars ships a different build of the same QCA6490 firmware.  This image was extracted
     * from the phone's own NON-HLOS.bin (image/amss.bin, sha256
     * 7c2b2a98265da095...); the check is still an identity check, it just names the right file.
     */
    uint32_t given = firmware ? wifi_crc32(firmware, WIFI_DMA_SIZE) : 0;
    if (!firmware || size < WIFI_DMA_SIZE || size > (32u << 20) || memcmp(firmware, "\177ELF", 4)) {
        hakiospcie_tl("wifi-pcie: firmware %s is missing, too small, or not an ELF image\n", name);
        return false;
    }
    if (!wifi_fw[0] && (size != 5236304 || given != 0xb163aa48u)) {
        hakiospcie_tl("wifi-pcie: original-device firmware missing or BHI prefix checksum mismatch\n");
        return false;
    }
    if (wifi_fw[0]) {
        hakiospcie_tl("wifi-pcie: firmware %s: %llu bytes, BHI prefix crc %#x, identity not checked\n",
            name, (unsigned long long)size, given);
    }
    memcpy((void *)dma_space.data, firmware, WIFI_DMA_SIZE);
    if (wifi_crc32((const uint8_t *)dma_space.data, WIFI_DMA_SIZE) != given) {
        hakiospcie_tl("wifi-pcie: the copy in the DMA buffer is not the image we were given\n");
        return false;
    }
    dma_flush(dma_space.data, WIFI_DMA_SIZE);
    hakiospcie_tl("wifi-pcie: stage 17 transferring verified original-device BHI prefix, 524288 bytes\n");
    if (!bhi_request(WIFI_DMA_IOVA, WIFI_DMA_SIZE)) { return false; }
    uint32_t status = 0, ee = 0, fsr = 0, global = 0;
    bool ready = false;
    for (unsigned i = 0; i < 1000; i++) {
        status = rd(bar, 0x12c); ee = rd(bar, 0x128);
        fsr = rd(dma_space.cb, 0x58); global = rd(dma_space.mmio, 0x48);
        if ((fsr & WIFI_FSR_FAULT) || global || (status >> 30) == 3) { break; }
        if ((status >> 30) == 2 && ee == 1) { ready = true; break; }
        pause_us(10000);
    }
    hakiospcie_tl("wifi-pcie: BHI result status %#x EE %u MHI %#x FSR %#x global %#x error %#x\n",
        status, ee, rd(bar, 0x48), fsr, global, rd(bar, 0x130));
    if (!ready) { return false; }
    hakiospcie_tl("wifi-pcie: stage 17 BHI transfer complete; execution environment SBL; no SMMU fault\n");
    return true;
}
