/*
 * The phone's flash as iOS expects it: many commands at once, interrupts instead of waiting, and the data disk directly on it.
 *
 * NativeUfs (UniXNU) brings the UFS controller up and serves one command at a time while it waits for it. From the moment
 * interrupts are there this file takes the controller's list over: 32 commands in flight, each with its own descriptor, the data
 * going straight into the memory of whoever asked for it.
 *
 * iOS sees what an iPhone has: one SSD, disk0, as large as the phone's flash, with a partition table that lists "Container", where the
 * data really lies, and "System", the file system inside the signed system image: read-only, and every block of it is compared with the
 * signed list. The rest of the flash is not shown: it reads as zeros and cannot be written.
 *
 * That partition is a fixed part of the userdata partition, behind room for the system volumes:
 *   userdata + 24 GiB               one block that describes it, "ZFLASH01"
 *   userdata + 24 GiB + 1 MiB       the disk itself, up to the older store at the end of the partition
 * The first start copies the older store into it and changes nothing there, so an older image still finds its data. The copied file
 * system is smaller than the disk; ZetaFlashGrow lets Apple's own driver enlarge it while it is in use.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include "ZetaFlash.h"

extern "C" {
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
vm_offset_t phystokv(uint64_t pa);
uint64_t kvtophys(vm_offset_t va);
void zeta_shell_line(const char *format, ...);
}

namespace {
enum : uint32_t {
	kInterrupt = 32 + 265,          /* lahaina.dtsi: ufshc@1d84000, GIC_SPI 265, level */
	kSlots = 32, kDescriptor = 8192, kExtra = 256, kResponse = 512, kTable = 1024, kEntries = (kDescriptor - kTable) / 16,
	kBlock = 4096, kChunk = 256,    /* blocks in one command: 1 MiB */
	kIS = 0x20, kIE = 0x24, kHCS = 0x30, kDoorbell = 0x58, kFatal = 0x71880, kDone = 1,
};
enum Op : uint8_t { kRead, kWrite, kFlush, kUnmap };

struct Io {
	Io *next;
	IOStorageCompletion completion;
	IOMemoryDescriptor *memory;
	uint64_t bytes;
	int32_t left;
	IOReturn result;
	bool sync, finished;
};
struct Request {
	Request *next;
	Io *io;
	IOMemoryDescriptor *memory;     /* or */
	uint8_t *address;
	uint64_t offset, lba;
	uint32_t blocks;
	Op op;
	bool durable;
	uint8_t tries;
};

struct Engine {
	uintptr_t hc;
	uint8_t *list, *descriptors;
	uint64_t descriptors_physical;
	IOLock *lock, *bounce_lock;
	uint8_t *bounce;
	Request pool[192], *free_request, *first, *last, *slot[kSlots];
	Io ios[96], *free_io;
	uint32_t running, limit;
	volatile uint32_t interrupted;
	thread_t completer;
	bool coherent, dead;
	uint64_t allowed[4][2];         /* the only blocks that may be written: first, count */
};
Engine e;
volatile uint32_t on;                   /* 0 not yet, 1 being started, 2 works, 3 cannot */

inline uint32_t reg(unsigned at) { return *(volatile uint32_t *)(e.hc + at); }
inline void set(unsigned at, uint32_t v) { __asm__ volatile("dsb sy" ::: "memory"); *(volatile uint32_t *)(e.hc + at) = v; __asm__ volatile("dsb sy" ::: "memory"); }
inline void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

/* What a device that does not see the processor's caches needs, before it reads or writes and after it wrote */
void clean(uint64_t physical, uint64_t bytes)
{
	if (e.coherent) return;
	const uintptr_t at = phystokv(physical);
	for (uintptr_t p = at & ~63ul; p < at + bytes; p += 64) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/* The request's memory as pieces of at most 256 KiB. False: too many, or not where the controller can put data */
bool pieces(const Request *r, uint32_t *entry, uint32_t *count, bool afterwards)
{
	uint64_t left = (uint64_t)r->blocks * kBlock, at = r->offset, before = 0, room = 0; uint32_t n = 0;
	while (left) {
		uint64_t physical; IOByteCount length = 0;
		if (r->memory) physical = r->memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
		else { physical = kvtophys((vm_offset_t)r->address + at); length = kBlock - (physical & (kBlock - 1)); }
		if (!physical || !length) return false;
		if (length > left) length = left;
		const uint64_t mask = e.coherent ? 3 : 63;
		if ((physical | length) & mask) return false;
		clean(physical, length);
		at += length; left -= length;
		if (afterwards) continue;
		while (length) {
			uint64_t k = length < 262144 ? length : 262144;
			if (n && physical == before && room) {
				if (k > room) k = room;
				entry[-1] += (uint32_t)k; room -= k;
			} else {
				if (n == kEntries) return false;
				entry[0] = (uint32_t)physical; entry[1] = (uint32_t)(physical >> 32); entry[2] = 0; entry[3] = (uint32_t)k - 1;
				entry += 4; n++; room = 262144 - k;
			}
			physical += k; before = physical; length -= k;
		}
	}
	if (count) *count = n;
	return true;
}

void pump();
inline bool mine() { return current_thread() == e.completer; }

bool allowed(uint64_t lba, uint32_t blocks)
{
	for (auto &w : e.allowed) if (w[1] && lba >= w[0] && lba - w[0] < w[1] && blocks <= w[1] - (lba - w[0])) return true;
	return false;
}

/* With the lock: gives waiting requests to the controller while it has room. Filling a descriptor happens without the lock */
void start_some();

void finish(Request *r, IOReturn result)
{
	Io *io = r->io;
	IOLockLock(e.lock);
	if (result != kIOReturnSuccess && io->result == kIOReturnSuccess) io->result = result;
	r->next = e.free_request; e.free_request = r;
	const bool last = --io->left == 0, sync = io->sync;     /* a waiting caller's io is gone once it was told */
	if (last && io->sync) { io->finished = true; IOLockWakeup(e.lock, io, false); }
	IOLockWakeup(e.lock, &e.free_request, false);
	IOLockUnlock(e.lock);
	if (!last || sync) return;
	IOStorageCompletion c = io->completion; const IOReturn answer = io->result; const uint64_t bytes = answer ? 0 : io->bytes;
	if (io->memory) io->memory->complete();
	IOLockLock(e.lock); io->next = e.free_io; e.free_io = io; IOLockWakeup(e.lock, &e.free_io, false); IOLockUnlock(e.lock);
	c.action(c.target, c.parameter, answer, bytes);
}

bool fill(unsigned s, const Request *r)
{
	uint8_t *d = e.descriptors + s * kDescriptor; const uint64_t physical = e.descriptors_physical + s * kDescriptor;
	if (r->op >= kWrite && r->op != kFlush && !allowed(r->lba, r->blocks)) return false;
	uint32_t entries = 0; const uint32_t bytes = r->op <= kWrite ? r->blocks * kBlock : r->op == kUnmap ? 24 : 0;
	bzero(d, 32); bzero(d + kResponse, 128);
	d[0] = 1; d[1] = r->op == kRead ? 0x40 : bytes ? 0x20 : 0; d[3] = (uint8_t)s; be32(d + 12, bytes);
	uint8_t *c = d + 16;
	if (r->op <= kWrite) {
		c[0] = r->op == kRead ? 0x28 : 0x2a; c[1] = r->durable ? 8 : 0; be32(c + 2, (uint32_t)r->lba); c[7] = r->blocks >> 8; c[8] = (uint8_t)r->blocks;
		if (!pieces(r, (uint32_t *)(d + kTable), &entries, false)) return false;
	} else if (r->op == kUnmap) {
		uint8_t *l = d + kExtra; bzero(l, 24); l[1] = 22; l[3] = 16; be32(l + 12, (uint32_t)r->lba); be32(l + 16, r->blocks); c[0] = 0x42; c[8] = 24;
		uint32_t *t = (uint32_t *)(d + kTable); t[0] = (uint32_t)(physical + kExtra); t[1] = (uint32_t)((physical + kExtra) >> 32); t[2] = 0; t[3] = 23; entries = 1;
	} else c[0] = 0x35;
	uint32_t *w = (uint32_t *)(e.list + 32 * s);
	w[0] = 0x11000000u | (r->op == kRead ? 2u : bytes ? 1u : 0u) << 25; w[1] = 0; w[2] = 15; w[3] = 0;      /* with an interrupt */
	w[4] = (uint32_t)physical; w[5] = (uint32_t)(physical >> 32); w[6] = 128 | kResponse / 4 << 16; w[7] = entries | kTable / 4 << 16;
	clean(physical, kTable + 16 * entries); clean(kvtophys((vm_offset_t)w), 32);
	return true;
}

void start_some()
{
	for (;;) {
		IOLockLock(e.lock);
		if (!e.first || (e.running | e.limit) == ~0u) { IOLockUnlock(e.lock); return; }
		if (e.dead) {
			Request *r = e.first; e.first = r->next; IOLockUnlock(e.lock);
			finish(r, kIOReturnNotResponding); continue;
		}
		const unsigned s = (unsigned)__builtin_ctz(~(e.running | e.limit)); Request *r = e.first; e.first = r->next;
		e.limit |= 1u << s;             /* being filled */
		IOLockUnlock(e.lock);
		const bool good = fill(s, r);
		IOLockLock(e.lock);
		e.limit &= ~(1u << s);
		if (good) { e.slot[s] = r; e.running |= 1u << s; set(kDoorbell, 1u << s); }
		IOLockUnlock(e.lock);
		if (!good) { zeta_shell_line("zeta-flash: op %u lba %llx blocks %u cannot be done as asked", r->op, r->lba, r->blocks); finish(r, kIOReturnUnsupportedMode); }
	}
}

/* What became of the command in a slot: success, once more, or an error */
IOReturn answer(unsigned s, const Request *r, bool *again)
{
	const uint8_t *d = e.descriptors + s * kDescriptor + kResponse; const uint32_t *w = (const uint32_t *)(e.list + 32 * s);
	clean(kvtophys((vm_offset_t)w), 32); clean(e.descriptors_physical + s * kDescriptor + kResponse, 128);
	*again = false;
	/* Two entries of the list share a cache line: writing one back may put the neighbour's old 15, "not yet looked at", over the
	   controller's word. The answer in the descriptor shares its line with nobody and was cleared before, so it decides */
	const unsigned word = w[2] & 0xff;
	if ((word && word != 15) || d[0] != 0x21 || d[3] != s) {
		if (on == 2) zeta_shell_line("zeta-flash: slot %u op %u lba %llx: controller says %x, answer %x tag %x", s, r->op, r->lba, w[2] & 0xff, d[0], d[3]);
		*again = r->tries < 3; return kIOReturnIOError;
	}
	const unsigned status = d[7], key = d[34] & 0x7f, sense = (key == 0x70 || key == 0x71 ? d[36] : d[35]) & 15;
	if (!d[6] && !status) {
		if (r->op == kRead) (void)pieces(r, nullptr, nullptr, !e.coherent);
		return kIOReturnSuccess;
	}
	*again = r->tries < 8 && (status == 8 || status == 0x28 || (status == 2 && (sense == 6 || sense == 2 || sense == 11)));
	if (!*again) zeta_shell_line("zeta-flash: op %u lba %llx blocks %u refused: status %x sense %x %x %x", r->op, r->lba, r->blocks, status, sense, d[46], d[47]);
	return kIOReturnIOError;
}

void arrived(void *, uint32_t)
{
	*(volatile uint32_t *)(e.hc + kIE) = 0; __asm__ volatile("dsb sy" ::: "memory");
	e.interrupted = 1; thread_wakeup((event_t)&e.interrupted);
}

/* One look at the controller. Also called by completions that run on the completing thread and need something that is only
   there after others were completed: every command is claimed before it is looked at, so an inner call sees only the rest */
bool turn()
{
	const uint32_t status = reg(kIS);
	if (status) set(kIS, status);
	Request *ready[kSlots];
	IOLockLock(e.lock);
	if ((status & kFatal) && !e.dead) { e.dead = true; zeta_shell_line("zeta-flash: the controller failed: %x, state %x", status, reg(kHCS)); }
	const bool dead = e.dead; const uint32_t done = dead ? e.running : e.running & ~reg(kDoorbell);
	for (unsigned s = 0; s < kSlots; s++) { ready[s] = done >> s & 1 ? e.slot[s] : nullptr; if (ready[s]) e.slot[s] = nullptr; }
	e.running &= ~done; e.limit |= done;
	IOLockUnlock(e.lock);
	for (unsigned s = 0; s < kSlots; s++) if (Request *r = ready[s]) {
		bool again = false; const IOReturn result = dead ? kIOReturnNotResponding : answer(s, r, &again);
		IOLockLock(e.lock);
		e.limit &= ~(1u << s);
		if (again) { r->tries++; r->next = e.first; e.first = r; if (!r->next) e.last = r; }
		IOLockUnlock(e.lock);
		if (!again) finish(r, result);
	}
	start_some();
	return done != 0;
}
void pump() { if (!turn()) delay(20); }

void completer(void *, wait_result_t)
{
	e.completer = current_thread();
	for (;;) {
		if (turn()) continue;
		uint64_t until; clock_interval_to_deadline(e.running ? 100 : 5000, kMillisecondScale, &until);
		assert_wait_deadline((event_t)&e.interrupted, THREAD_UNINT, until);
		if (__atomic_exchange_n(&e.interrupted, 0, __ATOMIC_ACQUIRE)) { clear_wait(current_thread(), THREAD_AWAKENED); continue; }
		set(kIE, kDone | kFatal);
		thread_block(THREAD_CONTINUE_NULL);
		e.interrupted = 0;
	}
}

template <class T> T *take(T **from)
{
	IOLockLock(e.lock);
	while (!*from) {
		if (mine()) { IOLockUnlock(e.lock); pump(); IOLockLock(e.lock); }
		else IOLockSleep(e.lock, from, THREAD_UNINT);
	}
	T *t = *from; *from = t->next; IOLockUnlock(e.lock);
	return t;
}
void hold_bounce() { if (!mine()) IOLockLock(e.bounce_lock); else while (!IOLockTryLock(e.bounce_lock)) pump(); }

void queue(Io *io, Op op, IOMemoryDescriptor *memory, uint8_t *address, uint64_t lba, uint64_t blocks, bool durable)
{
	uint64_t at = 0; const uint32_t most = op == kUnmap ? 1u << 18 : kChunk;
	io->left = op == kFlush ? 1 : (int32_t)((blocks + most - 1) / most);
	do {
		Request *r = take(&e.free_request);
		*r = Request{nullptr, io, memory, address, at * kBlock, lba + at, (uint32_t)(blocks - at < most ? blocks - at : most), op, durable, 0};
		at += r->blocks;
		IOLockLock(e.lock);
		if (e.first) e.last->next = r; else e.first = r;
		e.last = r;
		IOLockUnlock(e.lock);
		start_some();
	} while (at < blocks);
}

IOReturn wait_for(Op op, uint8_t *address, uint64_t lba, uint64_t blocks, bool durable)
{
	Io io = {}; io.sync = true;
	queue(&io, op, nullptr, address, lba, blocks, durable);
	IOLockLock(e.lock);
	while (!io.finished) {
		if (mine()) { IOLockUnlock(e.lock); pump(); IOLockLock(e.lock); }
		else IOLockSleep(e.lock, &io, THREAD_UNINT);
	}
	IOLockUnlock(e.lock);
	return io.result;
}

/* For memory the controller cannot reach by itself: through a buffer of ours */
IOReturn through_bounce(bool write, IOMemoryDescriptor *memory, uint8_t *address, uint64_t lba, uint64_t blocks, bool durable)
{
	IOReturn result = kIOReturnSuccess;
	hold_bounce();
	for (uint64_t at = 0; at < blocks && !result;) {
		const uint32_t n = (uint32_t)(blocks - at < kChunk ? blocks - at : kChunk); const uint64_t bytes = (uint64_t)n * kBlock;
		if (write) { if (memory) memory->readBytes(at * kBlock, e.bounce, bytes); else memcpy(e.bounce, address + at * kBlock, bytes); }
		result = wait_for(write ? kWrite : kRead, e.bounce, lba + at, n, durable);
		if (!write && !result) { if (memory) memory->writeBytes(at * kBlock, e.bounce, bytes); else memcpy(address + at * kBlock, e.bounce, bytes); }
		at += n;
	}
	IOLockUnlock(e.bounce_lock);
	return result;
}

/* Does the controller see the processor's caches? Leaves changed lines in them where it is about to write, and looks who wins */
bool sees_caches()
{
	uint8_t *b = e.bounce;
	if (wait_for(kRead, b, 1, 1, false)) return false;
	memcpy(b + 2 * kBlock, b, kBlock); memset(b, 0x5a, kBlock);
	e.coherent = true;
	const bool good = !wait_for(kRead, b, 1, 1, false) && !memcmp(b, b + 2 * kBlock, kBlock);
	e.coherent = false;
	for (uintptr_t p = (uintptr_t)b; p < (uintptr_t)b + kBlock; p += 64) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
	return good;
}
}

extern "C" bool zeta_flash_on(void) { return on == 2; }

/* Called with nothing else using the controller. False: try again later, or never */
extern "C" bool zeta_flash_take_over(uintptr_t controller, uint8_t *list)
{
	uint32_t expected = 0;
	if (on || !__atomic_compare_exchange_n(&on, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return on == 2;
	e.hc = controller; e.list = list;
	if (!e.lock) {
		IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone, kSlots * kDescriptor, 16384);
		e.bounce = (uint8_t *)IOMallocAligned(kChunk * kBlock, 16384); e.lock = IOLockAlloc(); e.bounce_lock = IOLockAlloc();
		if (!d || !e.bounce || !e.lock || !e.bounce_lock) { on = 3; return false; }
		IOByteCount whole = 0; e.descriptors = (uint8_t *)d->getBytesNoCopy(); e.descriptors_physical = d->getPhysicalSegment(0, &whole, kIOMemoryMapperNone);
		if (whole < kSlots * kDescriptor) { on = 3; return false; }
		for (auto &r : e.pool) { r.next = e.free_request; e.free_request = &r; }
		for (auto &i : e.ios) { i.next = e.free_io; e.free_io = &i; }
		const uint32_t slots = (reg(0) & 31) + 1; e.limit = slots == 32 ? 0 : ~0u << slots;
	}
	if (gic_v3_spi_attach(kInterrupt, false, arrived, nullptr) != KERN_SUCCESS) { on = 0; return false; }
	thread_t thread;
	if (kernel_thread_start_priority(completer, nullptr, 81, &thread) != KERN_SUCCESS) { on = 3; return false; }
	thread_deallocate(thread);
	e.coherent = sees_caches();
	on = 2;
	zeta_shell_line("zeta-flash: %u commands at once, %s, state %x", (reg(0) & 31) + 1, e.coherent ? "sees the caches" : "does not see the caches", reg(kHCS));
	return true;
}

extern "C" void zeta_flash_allow(unsigned which, uint64_t first, uint64_t blocks) { e.allowed[which & 1][0] = first; e.allowed[which & 1][1] = blocks; }

extern "C" IOReturn zeta_flash_read(uint64_t lba, uint64_t blocks, void *to)
{
	if (!blocks || !to) return kIOReturnBadArgument;
	const IOReturn r = (uintptr_t)to & 63 ? kIOReturnUnsupportedMode : wait_for(kRead, (uint8_t *)to, lba, blocks, false);
	return r == kIOReturnUnsupportedMode ? through_bounce(false, nullptr, (uint8_t *)to, lba, blocks, false) : r;
}

extern "C" IOReturn zeta_flash_write(uint64_t lba, uint64_t blocks, const void *from, bool durable)
{
	if (!blocks || blocks > ~0u || !from || !allowed(lba, (uint32_t)blocks)) return kIOReturnBadArgument;
	const IOReturn r = (uintptr_t)from & 63 ? kIOReturnUnsupportedMode : wait_for(kWrite, (uint8_t *)from, lba, blocks, durable);
	return r == kIOReturnUnsupportedMode ? through_bounce(true, nullptr, (uint8_t *)from, lba, blocks, durable) : r;
}

extern "C" IOReturn zeta_flash_flush(void) { return wait_for(kFlush, nullptr, 0, 0, false); }

/* ---- the data disk --------------------------------------------------------------------------------------------------- */

namespace {
/* version 1 counts `first` from the start of the flash, version 2 from the start of the Android partition */
struct Label { char magic[8]; uint32_t version, bytes; uint64_t first, blocks; uint8_t seed[32]; uint64_t sum; };
uint64_t disk_first, disk_blocks, disk_total;
ZetaFlashWindow image; uint64_t system_first, system_blocks; volatile bool system_open;
bool in_system(uint64_t block, uint64_t blocks) { return system_blocks && block >= system_first && block + blocks <= system_first + system_blocks; }
IOReturn signed_blocks(const ZetaFlashWindow *w, uint64_t lba, uint64_t n, uint8_t *to);
enum : uint32_t { kClockAt = 8, kWordsAt = 16, kWords = 32 };   /* between the label and the disk: what the kernel said last */
struct Words { char magic[8]; uint32_t panic, log; uint64_t ticks; };
uint8_t *words;                                 /* memory for them, kept ready */
uint8_t *table;                                 /* six blocks: protective MBR, header, four with entries; the copy at the end is made from them */

void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
void le64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* `flash` is the header of the flash's own table: how large its first unit is, and an identity that stays. The phone's 128 GB (or
   256, 512) are spread over several units, so the SSD is as large as the SSD of an iPhone of that size: 127989493760 bytes, just below, as iOS rounds up */
bool make_table(const uint8_t *flash)
{
	static const uint8_t apfs[16] = {0xef, 0x57, 0x34, 0x7c, 0, 0, 0xaa, 0x11, 0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac};       /* 7C3457EF-0000-11AA-AA11-00306543ECAC */
	uint64_t last; memcpy(&last, flash + 32, 8);
	if (memcmp(flash, "EFI PART", 8) || last > 0xffffffff || last < disk_first + disk_blocks + 5) return false;
	if (!table && !(table = (uint8_t *)IOMallocAligned(6 * kBlock, kBlock))) return false;
	for (disk_total = 31247435; disk_total <= last;) disk_total *= 2;
	last = disk_total - 1; bzero(table, 6 * kBlock);
	table[446 + 4] = 0xee; table[446 + 2] = 2; memset(table + 446 + 5, 0xff, 3); le32(table + 446 + 8, 1); le32(table + 446 + 12, (uint32_t)last); table[510] = 0x55; table[511] = 0xaa;
	uint8_t *n = table + 2 * kBlock; memcpy(n, apfs, 16); memcpy(n + 16, flash + 56, 16); n[16] ^= 1; le64(n + 32, disk_first); le64(n + 40, disk_first + disk_blocks - 1);
	for (int i = 0; i < 9; i++) n[56 + 2 * i] = "Container"[i];
	if (system_blocks) {
		if (system_first + system_blocks > disk_first) return false;
		memcpy(n + 128, n, 32); n[128 + 16] ^= 3; le64(n + 160, system_first); le64(n + 168, system_first + system_blocks - 1);
		n[128 + 55] = 0x10;                     /* attribute 60: read-only */
		for (int i = 0; i < 6; i++) n[128 + 56 + 2 * i] = "System"[i];
	}
	uint8_t *h = table + kBlock; memcpy(h, "EFI PART", 8); le32(h + 8, 0x10000); le32(h + 12, 92); le64(h + 24, 1); le64(h + 32, last); le64(h + 40, 6); le64(h + 48, last - 5); memcpy(h + 56, flash + 56, 16);
	le64(h + 72, 2); le32(h + 80, 128); le32(h + 84, 128); le32(h + 88, crc32(0, n, 16384)); le32(h + 16, crc32(0, h, 92));
	return true;
}

/* A block outside the partition */
void table_block(uint64_t at, uint8_t *to)
{
	bzero(to, kBlock);
	if (at < 6) memcpy(to, table + at * kBlock, kBlock);
	else if (at >= disk_total - 5 && at < disk_total - 1) memcpy(to, table + (at - (disk_total - 5) + 2) * kBlock, kBlock);
	else if (at == disk_total - 1) {
		memcpy(to, table + kBlock, kBlock); le64(to + 24, at); le64(to + 32, 1); le64(to + 72, disk_total - 5); le32(to + 16, 0); le32(to + 16, crc32(0, to, 92));
	}
}

uint64_t sum(const Label *l) { uint64_t h = 14695981039346656037ull; for (const uint8_t *p = (const uint8_t *)l; p < (const uint8_t *)&l->sum; p++) h = (h ^ *p) * 1099511628211ull; return h; }
}

extern "C" uint64_t zeta_flash_disk_blocks(void) { return disk_blocks; }
extern "C" uint64_t zeta_flash_disk_total(void) { return disk_total; }

/* Finds the data disk: its label is 24 GiB into the Android partition, behind the system image (ios/filesystem.py writes both). `limit` is where it must end */
extern "C" bool zeta_flash_disk_open(uint64_t userdata, uint64_t image_blocks, uint64_t limit)
{
	const uint64_t place = userdata + (24ull << 18), first = place + 256;
	if (!zeta_flash_on() || image_blocks + 1024 > (24ull << 18) || first >= limit || limit > 0xffffffff) return false;
	uint8_t *block = (uint8_t *)IOMallocAligned(kBlock, kBlock); const Label *l = (const Label *)block;
	if (!block) return false;
	bool good = !zeta_flash_read(place, 1, block) && !memcmp(l->magic, "ZFLASH01", 8) && l->first == (l->version == 1 ? first : first - userdata) && l->version - 1 < 2 && l->sum == sum(l) && l->blocks <= limit - first;
	if (good) {
		disk_first = first; disk_blocks = l->blocks; zeta_flash_allow(1, first, disk_blocks); e.allowed[2][0] = place + kWordsAt; e.allowed[2][1] = kWords; e.allowed[3][0] = place + kClockAt; e.allowed[3][1] = 1; if (!words) words = (uint8_t *)IOMallocAligned(kWords * kBlock, 16384);
		if (zeta_flash_read(1, 1, block) || !make_table(block)) { good = false; disk_blocks = 0; }
	}
	IOFreeAligned(block, kBlock);
	zeta_shell_line("zeta-flash: data disk at block %llx: %llu MiB%s", first, disk_blocks >> 8, good ? "" : ". There is no data disk: install the file system again");
	return good;
}

extern "C" IOReturn zeta_flash_disk_io(IOMemoryDescriptor *memory, uint64_t block, uint64_t blocks, IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
	if (!memory || !completion || !completion->action || !blocks || block >= disk_total || blocks > disk_total - block || memory->getLength() < blocks * kBlock) return kIOReturnBadArgument;
	const IODirection way = memory->getDirection();
	if (way != kIODirectionOut && way != kIODirectionIn) return kIOReturnBadArgument;
	const bool write = way == kIODirectionOut; const bool durable = write && attributes && (attributes->options & kIOStorageOptionForceUnitAccess);
	if (in_system(block, blocks)) {
		if (write) return kIOReturnNotWritable;
		while (!system_open) IOSleep(5);        /* the volumes it needs come first */
		return zeta_flash_window_io(&image, memory, (block * kBlock - image.first) / 512, blocks * 8, completion) ? kIOReturnSuccess : kIOReturnNotReady;
	}
	const IOReturn prepared = memory->prepare();
	if (prepared) return prepared;
	if (block < disk_first || block + blocks > disk_first + disk_blocks) {
		IOReturn r = write ? kIOReturnNotPermitted : kIOReturnSuccess;
		hold_bounce();
		for (uint64_t i = 0; i < blocks && !r; i++) {
			if (block + i >= disk_first && block + i < disk_first + disk_blocks) r = wait_for(kRead, e.bounce, block + i, 1, false);
			else if (in_system(block + i, 1)) r = signed_blocks(&image, block + i, 1, e.bounce);
			else table_block(block + i, e.bounce);
			if (!r) memory->writeBytes(i * kBlock, e.bounce, kBlock);
		}
		IOLockUnlock(e.bounce_lock);
		memory->complete(); completion->action(completion->target, completion->parameter, r, r ? 0 : blocks * kBlock);
		return kIOReturnSuccess;
	}
	/* memory that begins or ends inside a word (a cache line) goes through our buffer */
	bool direct = true; const uint64_t mask = e.coherent ? 3 : 63;
	for (uint64_t at = 0; at < blocks * kBlock && direct;) { IOByteCount n = 0; const uint64_t p = memory->getPhysicalSegment(at, &n, kIOMemoryMapperNone); direct = p && n && !((p | n) & mask); at += n; }
	if (!direct) {
		const IOReturn r = through_bounce(write, memory, nullptr, block, blocks, durable);
		memory->complete(); completion->action(completion->target, completion->parameter, r, r ? 0 : blocks * kBlock);
		return kIOReturnSuccess;
	}
	Io *io = take(&e.free_io);
	*io = Io{nullptr, *completion, memory, blocks * kBlock, 0, kIOReturnSuccess, false, false};
	queue(io, write ? kWrite : kRead, memory, nullptr, block, blocks, durable);
	return kIOReturnSuccess;
}

extern "C" IOReturn zeta_flash_disk_unmap(const IOBlockStorageDeviceExtent *extent, uint32_t count)
{
	for (; count; count--, extent++) {
		if (extent->blockStart < disk_first || extent->blockStart - disk_first >= disk_blocks || extent->blockCount > disk_blocks - (extent->blockStart - disk_first)) return kIOReturnBadArgument;
		if (!extent->blockCount) continue;
		if (const IOReturn r = wait_for(kUnmap, nullptr, extent->blockStart, extent->blockCount, false)) return r;
	}
	return kIOReturnSuccess;
}

/* ---- the system volumes ---------------------------------------------------------------------------------------------- */

#include "verified_root.h"
extern "C" { extern const struct vr_crypto vr_xnu_crypto; extern volatile uint64_t native_ufs_read_ticks, native_ufs_verify_ticks, native_ufs_verified_blocks, native_ufs_integrity_failures, native_ufs_block_failures, native_ufs_block_reads; }

namespace {
enum : uint32_t { kWindowChunk = 128, kSmall = 128 };           /* 512 KiB at once; up to 64 KiB is read by whoever asks */
struct Buffer { Buffer *next; uint8_t *data; };
struct Job { Job *next; ZetaFlashWindow window; IOMemoryDescriptor *memory; uint64_t block, count; IOStorageCompletion completion; };
Buffer buffers[8], *free_buffer; Job jobs[64], *free_job, *first_job, *last_job; bool readers;

}
namespace {
IOReturn signed_blocks(const ZetaFlashWindow *w, uint64_t lba, uint64_t n, uint8_t *to)
{
	const uint64_t t0 = mach_absolute_time(); const IOReturn r = wait_for(kRead, to, lba, n, false); const uint64_t t1 = mach_absolute_time();
	__atomic_fetch_add(&native_ufs_read_ticks, t1 - t0, __ATOMIC_RELAXED);
	if (r) return r;
	for (uint64_t i = 0; i < n; i++) {
		const uint64_t at = lba + i - w->first / kBlock, offset = at * kBlock;
		if (offset >= w->bytes) return kIOReturnBadArgument;
		if (vr_verify_block((const vr_view *)w->view, at, to + i * kBlock, w->bytes - offset < kBlock ? w->bytes - offset : kBlock, &vr_xnu_crypto) != VR_OK) {
			__atomic_fetch_add(&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
			zeta_shell_line("zeta-flash: block %llx of a system volume is not what was signed", at); return kIOReturnNotPrivileged;
		}
	}
	__atomic_fetch_add(&native_ufs_verify_ticks, mach_absolute_time() - t1, __ATOMIC_RELAXED); __atomic_fetch_add(&native_ufs_verified_blocks, n, __ATOMIC_RELAXED);
	return kIOReturnSuccess;
}

IOReturn read_window(const ZetaFlashWindow *w, IOMemoryDescriptor *memory, uint64_t block, uint64_t count, uint8_t *buffer, uint64_t *done)
{
	uint64_t start = w->first + block * 512, left = count * 512;
	while (left) {
		const uint64_t lba = (start + *done) / kBlock, skip = (start + *done) % kBlock; uint64_t n = (skip + left + kBlock - 1) / kBlock;
		if (n > kWindowChunk) n = kWindowChunk;
		if (const IOReturn r = signed_blocks(w, lba, n, buffer)) return r;
		uint64_t good = n * kBlock - skip; if (good > left) good = left;
		if (memory->writeBytes(*done, buffer + skip, good) != good) return kIOReturnIOError;
		*done += good; left -= good; __atomic_fetch_add(&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
	}
	return kIOReturnSuccess;
}

void serve(const ZetaFlashWindow *w, IOMemoryDescriptor *memory, uint64_t block, uint64_t count, IOStorageCompletion c, Buffer *b)
{
	uint64_t done = 0; const IOReturn r = read_window(w, memory, block, count, b->data, &done);
	if (r) __atomic_fetch_add(&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
	IOLockLock(e.lock); b->next = free_buffer; free_buffer = b; IOLockWakeup(e.lock, &free_buffer, true); IOLockUnlock(e.lock);
	c.action(c.target, c.parameter, r, done);
}

void reader(void *, wait_result_t)
{
	for (;;) {
		Job *j = nullptr;
		IOLockLock(e.lock);
		while (!first_job) IOLockSleep(e.lock, &first_job, THREAD_UNINT);
		j = first_job; first_job = j->next;
		IOLockUnlock(e.lock);
		const Job job = *j;
		IOLockLock(e.lock); j->next = free_job; free_job = j; IOLockWakeup(e.lock, &free_job, true); IOLockUnlock(e.lock);
		serve(&job.window, job.memory, job.block, job.count, job.completion, take(&free_buffer));
	}
}
}

/* The arguments are already checked; `count` in sectors of 512 bytes */
extern "C" bool zeta_flash_window_io(const ZetaFlashWindow *w, IOMemoryDescriptor *memory, uint64_t block, uint64_t count, IOStorageCompletion *completion)
{
	if (!zeta_flash_on()) return false;
	hold_bounce();
	if (!readers) {
		for (auto &b : buffers) if ((b.data = (uint8_t *)IOMallocAligned(kWindowChunk * kBlock, 16384))) { b.next = free_buffer; free_buffer = &b; }
		for (auto &j : jobs) { j.next = free_job; free_job = &j; }
		for (int i = 0; i < 4 && free_buffer; i++) { thread_t t; if (kernel_thread_start_priority(reader, nullptr, 80, &t) == KERN_SUCCESS) { thread_deallocate(t); readers = true; } }
	}
	IOLockUnlock(e.bounce_lock);
	if (!readers) return false;
	Buffer *b = nullptr;
	if (count <= kSmall) { IOLockLock(e.lock); if ((b = free_buffer)) free_buffer = b->next; IOLockUnlock(e.lock); }
	if (b) { serve(w, memory, block, count, *completion, b); return true; }
	Job *j = take(&free_job); *j = Job{nullptr, *w, memory, block, count, *completion};
	IOLockLock(e.lock);
	if (first_job) last_job->next = j; else first_job = j;
	last_job = j; IOLockWakeup(e.lock, &first_job, true);
	IOLockUnlock(e.lock);
	return true;
}

/* The system image as a partition of the SSD: before zeta_flash_disk_open. The image has a partition table of its own, sectors of
   512 bytes, and one file system in it. False: it stays a disk of its own */
extern "C" bool zeta_flash_system(const ZetaFlashWindow *w)
{
	bool good = false;
	if (!zeta_flash_on() || w->first % kBlock || w->bytes < 1 << 20) return false;
	hold_bounce();
	const uint8_t *h = e.bounce + 512, *n = e.bounce + 1024; uint64_t first = 0, last = 0; const IOReturn r = signed_blocks(w, w->first / kBlock, 8, e.bounce);
	if (!r && !memcmp(h, "EFI PART", 8) && h[72] == 2 && h[84] == 128) {
		memcpy(&first, n + 32, 8); memcpy(&last, n + 40, 8);
		good = first && !(first % 8) && !((last + 1) % 8) && last > first && last < w->bytes / 512 && !n[128];
	}
	if (!good) zeta_shell_line("zeta-flash: system image at %llx, %llx bytes: read %x, table %x %x %x, partition %llx-%llx", w->first, w->bytes, r, *(const uint32_t *)h, h[72], h[84], first, last);
	IOLockUnlock(e.bounce_lock);
	if (good) { image = *w; system_first = w->first / kBlock + first / 8; system_blocks = (last + 1 - first) / 8; }
	return good;
}
extern "C" void zeta_flash_system_open(void) { system_open = true; }
extern "C" bool zeta_flash_is_system(uint64_t first) { return system_blocks && first == system_first; }

/* ---- the file system grows with its disk ---------------------------------------------------------------------------- */

/* Asks APFS, the way Apple's own tools do, to use the whole disk below the container: input 0. It may be in use meanwhile.
   The media's own size says nothing about the container's: APFS shows the disk's. 0: done; ENOENT: no container of ours is there yet */
extern "C" int zeta_flash_grow(IOService *disk)
{
	enum { kResizeContainer = 2 };
	OSDictionary *match = IOService::serviceMatching("AppleAPFSContainer"); int result = ENOENT;
	OSIterator *all = match ? IOService::getMatchingServices(match) : nullptr;
	OSSafeReleaseNULL(match);
	while (OSObject *o = all ? all->getNextObject() : nullptr) {
		IOService *container = OSDynamicCast(IOService, o); IORegistryEntry *up = container;
		while (up && up != disk) up = up->getParentEntry(gIOServicePlane);
		if (!up) continue;
		IOUserClient *client = nullptr; IOReturn r = container->newUserClient(kernel_task, kernel_task, 0, nullptr, &client);
		uint64_t in = 0, out[2] = {};
		if (!r && client) {
			IOExternalMethodArguments a = {}; a.version = kIOExternalMethodArgumentsCurrentVersion; a.selector = kResizeContainer;
			a.structureInput = &in; a.structureInputSize = sizeof in; a.structureOutput = out; a.structureOutputSize = sizeof out;
			r = client->externalMethod(kResizeContainer, &a, nullptr, nullptr, nullptr);
			client->clientClose(); client->release();
		}
		zeta_shell_line("zeta-flash: the data file system may use %llu MiB: answer %x %llx", disk_blocks >> 8, r, out[0]);
		result = r || (uint32_t)out[0] ? EIO : 0;
		break;
	}
	OSSafeReleaseNULL(all);
	return result;
}

/* ---- last words --------------------------------------------------------------------------------------------------------
 * When the kernel panics, nothing of it leaves the phone: USB is gone and the reset clears the memory. So the report and the end of
 * the kernel log go to the flash, and the next start tells them. Nothing can be relied on here: no locks, no sleep, no interrupts. */
extern "C" bool zeta_flash_last_words(const char *report, uint32_t length, const char *ring, uint32_t ring_size, uint32_t ring_at)
{
	if (on != 2 || !words || e.dead) return false;
	const auto ticks = [] { uint64_t v; __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v)); return v; };
	const auto quiet = [&](uint32_t bits) { for (const uint64_t end = ticks() + 2 * 19200000; reg(kDoorbell) & bits;) if (ticks() > end) return false; return true; };
	(void)quiet(~0u); const uint32_t busy = reg(kDoorbell); if (busy == ~0u) return false;
	const unsigned s = 31 - (unsigned)__builtin_clz(~busy); uint8_t *b = words;     /* others begin with the first free one */ const uint32_t room = kWords * kBlock;
	Words *w = (Words *)b; bzero(b, room); memcpy(w->magic, "ZLASTWRD", 8); w->ticks = ticks();
	/* the report begins with a header of numbers */
	uint32_t from = 0; while (from + 6 < length && memcmp(report + from, "panic(", 6)) from++;
	if (from + 6 >= length) from = 0;
	w->panic = length - from < 49152 ? length - from : 49152; memcpy(b + sizeof *w, report + from, w->panic);
	w->log = room - (uint32_t)sizeof *w - w->panic; if (w->log > ring_size) w->log = ring_size;
	for (uint32_t i = 0; i < w->log; i++) b[sizeof *w + w->panic + i] = (uint8_t)ring[(ring_at + ring_size - w->log + i) % ring_size];
	Request r = {nullptr, nullptr, nullptr, b, 0, e.allowed[2][0], kWords, kWrite, true, 0};
	if (!fill(s, &r)) return false;
	set(kDoorbell, 1u << s); return quiet(1u << s);
}
/* What an iPhone's small chips remember, in a block of its own between the label and the last words: 0 the clock's offset from the PMIC's
   counter (ZetaClock.inc), 1 the day the battery packs were first used, 2 and 3 the packs' resistance (ZetaBatteryIo.cpp) */
extern "C" bool zeta_flash_note(unsigned which, int64_t *value, bool write)
{
	struct Record { char magic[8]; int64_t value, check; };
	static const char names[4][9] = {"ZCLOCK01", "ZFIRST01", "ZRESIS01", "ZRESIS02"};
	static volatile UInt32 busy;
	uint8_t *b = which < 4 && disk_first && e.allowed[3][1] ? (uint8_t *)IOMallocAligned(kBlock, kBlock) : nullptr;
	if (!b) return false;
	Record *r = (Record *)(b + 64 * which);
	while (!OSCompareAndSwap(0, 1, &busy)) IOSleep(2);
	bool good = !zeta_flash_read(e.allowed[3][0], 1, b);
	if (good && write) {
		memcpy(r->magic, names[which], 8); r->value = *value; r->check = ~*value;
		good = !zeta_flash_write(e.allowed[3][0], 1, b, true);
	} else if (good && (good = !memcmp(r->magic, names[which], 8) && r->check == ~r->value)) *value = r->value;
	busy = 0;
	IOFreeAligned(b, kBlock);
	return good;
}
extern "C" bool zeta_flash_clock(int64_t *offset, bool write) {return zeta_flash_note(0, offset, write);}
extern "C" void zeta_flash_tell_last_words(void)
{
	uint8_t *b = disk_first ? (uint8_t *)IOMallocAligned(kWords * kBlock, 16384) : nullptr; const Words *w = (const Words *)b;
	if (!b) return;
	if (!zeta_flash_read(e.allowed[2][0], kWords, b) && !memcmp(w->magic, "ZLASTWRD", 8) && w->panic <= kWords * kBlock && w->log <= kWords * kBlock - w->panic - sizeof *w) {
		zeta_shell_line("zeta-last: the kernel stopped %llu s after the phone's start", w->ticks / 19200000);
		const char *text = (const char *)b + sizeof *w; const uint32_t sizes[2] = {w->panic, w->log};
		for (int part = 0; part < 2; text += sizes[part++])
			for (uint32_t at = part && sizes[part] > 12000 ? sizes[part] - 12000 : 0, k = 0; at < sizes[part]; at += k + 1) {
				char line[200]; for (k = 0; at + k < sizes[part] && k < sizeof line - 1 && text[at + k] != '\n'; k++) line[k] = text[at + k] >= 32 ? text[at + k] : ' ';
				line[k] = 0; if (k == sizeof line - 1) k--;
				if (line[0]) { zeta_shell_line("zeta-last: %c %s", part ? 'l' : 'p', line); IOSleep(2); }
			}
		bzero(b, kBlock); (void)zeta_flash_write(e.allowed[2][0], 1, b, true);
	}
	IOFreeAligned(b, kWords * kBlock);
}
