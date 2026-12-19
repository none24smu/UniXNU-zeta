/* Part of lx_base.c: memory, socket buffers and firmware files (included in order). */
/* ---- memory ------------------------------------------------------------------------------------- */

/* kmalloc(): the size goes in front, because kfree() is not told it. */
static volatile long allocations, allocated;	/* pieces out now, and their bytes: for lx_memory_say() */

void *
lkpi_kmalloc(size_t size, gfp_t flags)
{
	size_t *block = lx_os_alloc(size + 16);

	if (block == NULL) {
		return (NULL);
	}
	block[0] = size + 16;
	__sync_fetch_and_add(&allocations, 1);
	__sync_fetch_and_add(&allocated, (long)(size + 16));
	return (block + 2);
}

void
lkpi_kfree(const void *memory)
{
	size_t *block = (size_t *)(uintptr_t)memory - 2;

	if (memory != NULL) {
		__sync_fetch_and_sub(&allocations, 1);
		__sync_fetch_and_sub(&allocated, (long)block[0]);
		lx_os_free(block, block[0]);
	}
}

void *
_ioremap_attr(vm_paddr_t physical, unsigned long size, int attributes)
{
	return (lx_os_map_registers(physical, size));
}

void
iounmap(void *address)
{
}

/*
 * Memory the radio itself reads and writes: its rings, and the buffers it fills. The radio
 * reaches memory through the SoC's SMMU, which lets it see what it has been shown and nothing
 * else; so all such memory comes out of one piece, taken once, which the kernel's side shows
 * the radio and says the radio's address of (lx_os_radio_memory()). That piece is not behind
 * the processor's cache: there is nothing to do between our writing and the radio's reading,
 * or the other way round. The low 12 MB stays with the firmware's QMI windows; the next
 * 7 MB is handed out for good, a stretch at a time (rings); the rest is slots of one size,
 * taken and given back (buffers).
 */
#define POOL_SIZE	(45u << 20)
#define POOL_FW		(12u << 20)		/* QMI board/calibration windows and M3 staging */
#define POOL_RINGS	(19u << 20)		/* 7 MB of rings above the firmware windows */
#define POOL_SLOT	3328u			/* 3200-byte CE2 payload plus 128-byte skb pad */
#define POOL_SLOTS	((POOL_SIZE - POOL_RINGS) / POOL_SLOT)

static struct {
	uint8_t *memory;
	unsigned long long address;		/* the radio's, of the first byte */
	uint32_t rings_used;
	uint32_t free_slots[POOL_SLOTS], free_count;
} pool;

int
lx_pool_init(void)
{
	if (pool.memory != NULL) {
		return (0);
	}
	pool.memory = lx_os_radio_memory(POOL_SIZE, &pool.address);
	if (pool.memory == NULL) {
		return (ENOMEM);
	}
	for (uint32_t i = 0; i < POOL_SLOTS; i++) {
		pool.free_slots[i] = POOL_SLOTS - 1 - i;
	}
	pool.free_count = POOL_SLOTS;
	printf("lx: %u MB for the radio to read and write; it knows them from %#llx on\n", POOL_SIZE >> 20, pool.address);
	return (0);
}

static bool
in_pool(const void *memory, size_t size)
{
	return ((const uint8_t *)memory >= pool.memory && (const uint8_t *)memory + size <= pool.memory + POOL_SIZE);
}

void *
linux_dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flag)
{
	uint32_t at;

	/* Pages, not 64-byte chunks: the radio is handed these addresses and it
	 * refuses one that is not on a page boundary (the firmware's own SMMU
	 * takes the segment base as a page). */
	size = roundup2(size, 4096);
	lx_os_lock();
	at = POOL_FW + pool.rings_used;
	if (pool.memory == NULL || at + size > POOL_RINGS) {
		lx_os_unlock();
		printf("lx: no room for %zu more bytes of rings\n", size);
		return (NULL);
	}
	pool.rings_used += size;
	lx_os_unlock();
	bzero(pool.memory + at, size);
	*dma_handle = pool.address + at;
	return (pool.memory + at);
}

void
kmem_free(void *address, vm_size_t size)
{
	/* (dma_free_coherent() ends here: rings are not given back) */
}

/*
 * Linux's memory for a device that need not be coherent: the same piece. (The data path takes a
 * few kilobytes of it for every traffic class of a station it meets, and gives them back when
 * the station goes: here they stay taken, like the rings.)
 */
void *
dma_alloc_noncoherent(struct device *dev, size_t size, dma_addr_t *handle, enum dma_data_direction direction, gfp_t gfp)
{
	return (linux_dma_alloc_coherent(dev, size, handle, gfp));
}

void
dma_free_noncoherent(struct device *dev, size_t size, void *memory, dma_addr_t handle, enum dma_data_direction direction)
{
}

/*
 * FreeBSD's question for the physical address of memory, which LinuxKPI asks before it hands
 * memory to a device. Here the answer is the radio's address, for memory of the pool; no other
 * memory has one (0, which lkpi_dma_map_phys() below then refuses).
 */
vm_paddr_t
pmap_kextract(vm_offset_t va)
{
	return (in_pool((void *)va, 1) ? pool.address + ((uint8_t *)va - pool.memory) : 0);
}

/* A buffer handed to the radio: it must be the pool's. */
dma_addr_t
lkpi_dma_map_phys(struct device *dev, vm_paddr_t address, size_t length, enum dma_data_direction direction, unsigned long attributes)
{
	if (address < pool.address || address + length > pool.address + POOL_SIZE) {
		printf("lx: memory is given to the radio that it cannot reach (%zu bytes)\n", length);
		return (DMA_MAPPING_ERROR);
	}
	return (address);
}

void
lkpi_dma_unmap(struct device *dev, dma_addr_t address, size_t length, enum dma_data_direction direction, unsigned long attributes)
{
}

void
linuxkpi_dma_sync(struct device *dev, dma_addr_t address, size_t length, bus_dmasync_op_t op)
{
}

/* ---- socket buffers --------------------------------------------------------------------------- */

/* The buffer's description and what LinuxKPI keeps behind it come from kmalloc(); its data is a slot of the pool. */
struct sk_buff *
linuxkpi_dev_alloc_skb(size_t size, gfp_t gfp)
{
	size_t all = roundup2(sizeof(struct sk_buff), 64) + sizeof(struct skb_shared_info) + 64;
	struct sk_buff *skb;
	uint8_t *raw;
	uint32_t slot;

	if (size + NET_SKB_PAD > POOL_SLOT) {
		printf("lx: a buffer of %zu bytes is asked for; the slots are %u\n", size, POOL_SLOT);
		return (NULL);
	}
	raw = lkpi_kmalloc(all, gfp);
	if (raw == NULL) {
		return (NULL);
	}
	lx_os_lock();
	if (pool.free_count == 0) {
		lx_os_unlock();
		lkpi_kfree(raw);
		printf("lx: no buffer left\n");
		return (NULL);
	}
	slot = pool.free_slots[--pool.free_count];
	lx_os_unlock();
	skb = (struct sk_buff *)roundup2((uintptr_t)raw, 64);
	skb->m = raw;				/* (the field FreeBSD keeps for what is behind a buffer) */
	skb->prev = skb->next = skb;
	skb->shinfo = (struct skb_shared_info *)((uint8_t *)skb + roundup2(sizeof(struct sk_buff), 64));
	skb->truesize = size + NET_SKB_PAD;
	skb->head = skb->data = pool.memory + POOL_RINGS + (size_t)slot * POOL_SLOT;
	skb_reset_tail_pointer(skb);
	skb->end = skb->head + size + NET_SKB_PAD;
	skb_reserve(skb, NET_SKB_PAD);
	return (skb);
}

void
linuxkpi_kfree_skb(struct sk_buff *skb)
{
	if (skb == NULL) {
		return;
	}
	if (in_pool(skb->head, 1) && skb->head >= pool.memory + POOL_RINGS) {
		lx_os_lock();
		pool.free_slots[pool.free_count++] = (uint32_t)((skb->head - (pool.memory + POOL_RINGS)) / POOL_SLOT);
		lx_os_unlock();
	}
	lkpi_kfree(skb->m);
}

/* ---- firmware files ---------------------------------------------------------------------------- */

int
linuxkpi_firmware_request_nowarn(const struct linuxkpi_firmware **out, const char *name, struct device *dev)
{
	struct linuxkpi_firmware *fw;
	const void *data = NULL;
	unsigned long size = 0;
	int error = lx_os_firmware(name, &data, &size);

	printf("lx: the driver asks for the file \"%s\": %s\n", name, error == 0 ? "there" : "not there");
	if (error != 0) {
		return (-ENOENT);
	}
	fw = lkpi_kmalloc(sizeof(*fw), GFP_KERNEL);
	if (fw == NULL) {
		return (-ENOMEM);
	}
	fw->size = size;
	fw->data = data;
	*out = fw;
	return (0);
}

void
linuxkpi_release_firmware(const struct linuxkpi_firmware *fw)
{
	lkpi_kfree(fw);
}
