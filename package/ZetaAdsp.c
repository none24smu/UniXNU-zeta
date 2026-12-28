/*
 * The audio DSP of the Surface Duo 2 (zeta, SM8350), started for its battery manager.
 *
 * Ported from GuoTailor/mip (mars-ios26-port, MIT / APSL 2.0) patches/ci-battery.patch,
 * bsd/dev/star/annibale_adsp.c, written for the Xiaomi 11 Pro (mars, SM8350) on xnu-12377.121.6.
 * Every physical address below was checked against the Duo 2's shipped device tree
 * (vendor_boot_a, "Lahaina V2.1"): smem_region@80900000, pil_adsp_region@86100000 (0x2100000),
 * qcom,ipcc@408000, qcom,qmp-aop@c300000, rsc@18200000 (DRV2 0x18220000), cmd-db 0x80860000,
 * syscon@1f40000 (hwlock 3), qcom,spmi@c440000. The stock Duo adsp.mdt (modem_a image/) links at
 * 0x87300000, spans exactly 0x2100000 and marks every load segment relocatable, so it is written
 * at pil_adsp_region + (paddr - lowest), as Linux's qcom_mdt_load does.
 *
 * Zeta wiring: the kernel shell runs it ("adsp [N]", "adsp stop"; kits/zeta/ZetaShell.c), the
 * firmware is read from /private/var/ngpu/firmware/ (put there from SD2Firmware modem_a image/adsp.*),
 * and charger writes are off unless asked for (batt_sdp_ma defaults to 0 here, not mars' 900).
 *
 * On SM8350 the audio DSP (LPASS ADSP) also runs the battery's and the charger's management:
 * the fuel gauge and the charging. The operating system only asks it how things are through
 * PMIC_RTR_ADSP_APPS (owner 32778): Android's qti_battery_charger.c and Linux's qcom_battmgr.c
 * over pmic_glink.c speak that protocol. This driver brings the DSP up the way the rest of the
 * bring-up was first written for redwood/mars (hackios-mars drivers/audio/hakios.adsp.c), opens
 * GLINK and its PMIC_RTR_ADSP_APPS channel, asks the battery manager for the battery and USB
 * properties, and hands them to bsd/dev/star/zeta_battery.c and iokit/Kernel/ZetaBattery.cpp.
 *
 * Steps (boot-arg adsp=1 runs all of them on a thread of its own; adsp_step=N stops after N):
 *   1  reads   the shared memory: our partition with the DSP, its items, its last words
 *   2  reads   the firmware in the image (fw/adsp.mdt, fw/adsp.bNN), checks it against its header
 *   3  writes  the always-on processor's mailbox open, unless it is
 *   4  asks    TrustZone to take the image's header (image 1) and where the image will be; a
 *              DSP that a kernel before this one left running is asked to stop and shut down first
 *   5  writes  the image into the DSP's memory, and reads it back
 *   6  writes  our SMP2P item (429) into the shared memory, and our two marks of GLINK to zero
 *   7  asks    RPMh for the DSP's rails (lcx.lvl and lmx.lvl), writes "adsp: on" to the
 *              always-on processor, asks TrustZone to authenticate and start the DSP, and watches
 *              for its first words (answering in our item what SMP2P has us answer)
 *   8  reads   GLINK's queues
 *   9  writes  our side of GLINK: the versions, the channels opened both ways, our intents; from
 *              here a thread of ours listens, and the battery manager is asked every battmgr_ms
 *
 * More boot-args: adsp_trace=1 (every line of the steps), adsp_pause=MS, adsp_new=K,
 * adsp_wait=S, adsp_keep=1, adsp_again=1, adsp_memory=HEX, adsp_step=N.
 * Battery manager: battmgr=0 (off), battmgr=2/3 (every property once for the log), battmgr_ms=MS
 * (full round, default 1000), battmgr_plug=MS (USB/status look between rounds, default 250),
 * batt_sdp_ma=MA (the input/charge current limit given to the charger's mtbf-current property on
 * a computer's SDP port, default 900; 0 leaves the firmware's 500 mA), batt_sdp_icl=UA (standard
 * input current limit asked for, default 0), batt_usb_type=N (adapter type asked of the DSP for
 * an SDP port: 0 off, 2 DCP, 3 CDP), batt_fcc=UA (constant charge current asked of the DSP; 0
 * leaves it), batt_chg_div=N (charge counter divisor: 1 or 100).
 *
 * Addresses are from the phone's device tree (qcom,lpass@3700000, qcom,smp2p-adsp,
 * qcom,glink/adsp, qcom,ipcc@408000, power-controller@c300000, reserved-memory
 * pil_adsp_region@86100000), layouts from Linux (hakios.adsp.c / hakios.wifi.c).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>     /* xnu-12377: kmem_alloc and KMA_* moved here (mip patched vm_kern.h to include it) */
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h> /* vnode_size, as kern_exec.c includes it */
#include <sys/uio.h>
#include <sys/systm.h>
#include "ZetaBattery.h"
#include "ZetaScm.h"

extern void IOSleep(unsigned int milliseconds);

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);
#define ZETA_ADSP_FW_DIR        "/private/var/ngpu/firmware/"   /* on Data, survives reboots; the shell can mkdir and put here */
static const uint8_t *zeta_adsp_firmware(const char *name, uint64_t *size);
static void zeta_adsp_firmware_release(void);

static LCK_GRP_DECLARE(adsp_lock_group, "zeta-adsp");
static LCK_MTX_DECLARE(aop_mailbox_lock, &adsp_lock_group);
static LCK_MTX_DECLARE(smem_alloc_lock, &adsp_lock_group);
static LCK_MTX_DECLARE(rsc_lock, &adsp_lock_group);

#define STEPS                   9
#define LAST_STEP               9
#define ADSP_MEMORY_DEFAULT     0x86100000u     /* dt: reserved-memory pil_adsp_region@86100000 */
#define ADSP_MEMORY_SIZE        0x02100000u     /* zeta: pil_adsp_region's 33 MiB; 64 MiB would map pil_slpi_region@88200000 */
#define PAS_ADSP                1               /* dt: qcom,pas-id */

static uint32_t last_step, pause_ms = 2200;
static uint32_t step;
static uint32_t new_from;
static char last_write[96] = "nothing written";
static bool leaving;
static uint32_t adsp_memory = ADSP_MEMORY_DEFAULT;
static bool keep;

/* zeta: every line goes to the kernel log, which the USB log capture carries (there is no loader log to return to). */
static LCK_MTX_DECLARE(say_lock, &adsp_lock_group);
static bool quiet;

static void
say_line(const char *line, bool aloud)
{
	if (leaving) {
		printf("%s", line);
		return;
	}
	lck_mtx_lock(&say_lock);
	(void)aloud;
	printf("%s", line);
	lck_mtx_unlock(&say_lock);
}

static int say(const char *format, ...) __printflike(1, 2);
static int tell(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, false);
	return length;
}

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, true);
	return length;
}
#define printf say

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	IOSleep(ms);
}

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

static void
settle(void)
{
	__asm__ volatile ("dsb sy");
}

static bool
option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

/* ---- register access ------------------------------------------------------------------------------- */

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

static void
hold(void)
{
	if (step >= new_from && pause_ms && !leaving) {
		sleep_ms(pause_ms);
	}
}

static void
announce(const char *what)
{
	printf("adsp: step %u: %s\n", step, what);
	hold();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	value = rd(b->base + offset);
	printf("adsp: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	printf("adsp: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

#include "ZetaAdspPlatform.inc"

/* ---- step 1: the shared memory --------------------------------------------------------------------- */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t size = 0;

	announce("read our partition with the audio DSP in the shared memory (0x80900000), and its items");
	show_partition();
	if (dsp_words(&words)) {
		show_words("the DSP's item (443) is there: it has run since the phone was started", &words);
	} else {
		printf("adsp: %u: the DSP's SMP2P item (443) is not there: it has not run since the phone was started\n", step);
	}
	printf("adsp: %u: our SMP2P item (429): %s; GLINK's descriptor (478): %s, our queue (479): %s, the DSP's (480): %s\n", step,
	    smem_item(ITEM_SMP2P_OURS, &size) ? "there" : "not there", smem_item(478, &size) ? "there" : "NOT THERE",
	    smem_item(479, &size) ? "there" : "NOT THERE", smem_item(480, &size) ? "there" : "not there (the DSP makes it)");
	show_crash_reason();
	need(&ipcc);
	printf("adsp: %u: the doorbells say %#x\n", step, rd(ipcc.base + IPCC_RECEIVED));
	return smem_partition(SMEM_US, SMEM_ADSP, &size, &size) != 0;
}

/* ---- step 2: the firmware -------------------------------------------------------------------------- */

#define MDT_HASH(flags)         (((flags) >> 24 & 7) == 2)
#define MAX_SEGMENTS            48

struct elf_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

static struct {
	const uint8_t *header;
	uint64_t header_size;
	struct {
		uint32_t at;
		uint32_t file_size, memory_size;
		const uint8_t *file;
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size;
} image;

static const uint8_t *
image_file(const char *name, uint64_t *size)
{
	const uint8_t *data = zeta_adsp_firmware(name, size);

	if (data == NULL) {
		printf("adsp: %u: no " ZETA_ADSP_FW_DIR "%s: put SD2Firmware modem_a.img image/%s there\n", step, name, name);
	}
	return data;
}

static bool
step_firmware(void)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0, files = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0;
	uint8_t first[4] = { 0 };

	announce("find the audio DSP's image (" ZETA_ADSP_FW_DIR "adsp.mdt and its segments), and check it against its own header");
	zeta_adsp_firmware_release();
	image.segments = 0;
	header = image_file("adsp.mdt", &size);
	if (header == NULL) {
		return false;
	}
	image.header = header;
	image.header_size = size;
	count = size >= 52 + 2 * 32 ? header[44] | header[45] << 8 : 0;
	memcpy(first, header, size < sizeof(first) ? size : sizeof(first));
	if (size < 5 || memcmp(header, "\177ELF\1", 5) != 0 || count < 3 || count > MAX_SEGMENTS || 52 + 32 * count > size ||
	    size > PAGE_SIZE) {
		printf("adsp: %u: fw/adsp.mdt is not such a header (%02x %02x %02x %02x, %u segments, %llu bytes)\n", step, first[0],
		    first[1], first[2], first[3], count, size);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		memcpy(&segment, header + 52 + 32 * i, sizeof(segment));
		if (MDT_HASH(segment.flags)) {
			hashes = segment.file_size;
		}
		if (segment.type != 1 || MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		if (segment.file_size > segment.memory_size) {
			printf("adsp: %u: segment %u (%#x, %#x bytes, %#x of file) is longer than the room the header gives it\n", step, i,
			    segment.paddr, segment.memory_size, segment.file_size);
			return false;
		}
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
		highest = segment.paddr + segment.memory_size > highest ? segment.paddr + segment.memory_size : highest;
	}
	if (lowest == ~0u || (uint64_t)highest - lowest > ADSP_MEMORY_SIZE) {
		printf("adsp: %u: the image's segments span %#llx bytes, the DSP's memory is %#x\n", step,
		    (unsigned long long)(lowest == ~0u ? 0u : (uint64_t)highest - lowest), ADSP_MEMORY_SIZE);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		char name[16];

		memcpy(&segment, header + 52 + 32 * i, sizeof(segment));
		if (segment.type != 1 || MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		image.segment[image.segments].at = segment.paddr - lowest;
		image.segment[image.segments].file_size = segment.file_size;
		image.segment[image.segments].memory_size = segment.memory_size;
		image.segment[image.segments].file = NULL;
		if (segment.file_size != 0) {
			uint64_t file_size = 0;

			snprintf(name, sizeof(name), "adsp.b%02u", i);
			image.segment[image.segments].file = image_file(name, &file_size);
			if (image.segment[image.segments].file == NULL) {
				return false;
			}
			if (file_size != segment.file_size) {
				printf("adsp: %u: fw/%s has %llu bytes, the header says %u\n", step, name, file_size, segment.file_size);
				return false;
			}
			files += file_size;
		}
		image.segments++;
	}
	if (image.segments == 0 || 52 + 32 * count + (uint64_t)hashes != size) {
		printf("adsp: %u: not what TrustZone takes: %u segments to load, the lowest at %#x; the header file has %llu bytes, "
		    "the header %u and the hashes %u\n", step, image.segments, lowest, size, 52 + 32 * count, hashes);
		return false;
	}
	image.size = ((highest + 0xfff) & ~0xfffu) - lowest;
	printf("adsp: %u: the image is whole: a header of %llu bytes (%u of hashes), %u segments, %llu bytes of files, %#x "
	    "bytes of the DSP's %#x from %#x\n", step, size, hashes, image.segments, files, image.size, ADSP_MEMORY_SIZE, adsp_memory);
	return true;
}

/* ---- step 3: the mailbox --------------------------------------------------------------------------- */

static bool
step_mailbox(void)
{
	bool open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	lck_mtx_lock(&aop_mailbox_lock);
	open = mailbox_open();
	lck_mtx_unlock(&aop_mailbox_lock);
	return open;
}

/* ---- TrustZone, and stopping the DSP --------------------------------------------------------------- */

#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_ONE_VALUE           1
#define SCM_THREE_VALUES        3
#define SCM_VALUE_AND_BUFFER    (2 | 2 << 6)

static LCK_MTX_DECLARE(dsp_lock, &adsp_lock_group);
static bool rails_asked;
static bool dsp_started;
static bool stopped_by_its_word;
static uint32_t our_item;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;

static void link_stop(void);
static void battmgr_stop(void);

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	int64_t result;

	function |= SCM_64 | SCM_SIP;
	printf("adsp: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	*answer = 0;
	result = zeta_scm_call(function, arguments, first, second, third, answer);
	printf("adsp: %u: TrustZone returns %d, answer %#llx\n", step, (int32_t)result, *answer);
	return (int32_t)result;
}

static uint32_t
our_item_find(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_OURS, &size);

	return at != 0 && size >= sizeof(struct smp2p) && (uint64_t)at + sizeof(struct smp2p) <= SMEM_SIZE ? at : 0;
}

static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = features & SMP2P_RESTART_ACKS;
		smp2p_agreed = true;
		printf("adsp: %u: the DSP and we agree on SMP2P: version %u, features %#x\n", step, ours.version & 0xff, features);
	}
	if (smp2p_restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != smp2p_restart_acked) {
		smp2p_restart_acked = !smp2p_restart_acked;
		printf("adsp: %u: the DSP's flags say it has restarted (%#x): answered in our flags (bit 1 = %u), and its SMP2P doorbell\n",
		    step, theirs->flags, smp2p_restart_acked);
		smem_poke(our_item + SMP2P_AT_FLAGS, (ours.flags & ~SMP2P_RESTART_ACK) | (smp2p_restart_acked ? SMP2P_RESTART_ACK : 0));
		settle();
		wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	}
}

static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t at = our_item_find(), state, value_at;
	uint64_t asked, now;
	int entry = -1;

	if (at == 0 || !smem_peek(at, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: there is no SMP2P item of ours to ask it with\n", step);
		return false;
	}
	if (!dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: its item has no entry to answer in\n", step);
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		printf("adsp: %u: the DSP is not asked to stop: its entry says %#x, that it has stopped when asked before\n", step, state);
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		printf("adsp: %u: the DSP is not asked to stop first: its entry says %#x, not \"up\"\n", step, state);
		return false;
	}
	need(&ipcc);
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	printf("adsp: %u: about to ask the DSP to stop: bit 0 of our entry \"%s\" at %#lx, and its SMP2P doorbell\n", step,
	    OUR_ENTRY_STOP, SMEM_PHYS + value_at);
	snprintf(last_write, sizeof(last_write), "step %u asked the audio DSP to stop", step);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	printf("adsp: %u: %s after %llu.%03llu ms; its entry says %#x\n", step, state & DSP_STOP_ACK ?
	    "THE AUDIO DSP ACKNOWLEDGES THE STOP" : "THE AUDIO DSP DOES NOT ACKNOWLEDGE THE STOP", (now - asked) / 1000,
	    (now - asked) % 1000, state);
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	return (state & DSP_STOP_ACK) != 0;
}

static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;

	printf("adsp: %u: %s: the audio DSP is asked to stop, then TrustZone to shut it down\n", step, why);
	if (!leaving) {
		link_stop();
		battmgr_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	result = scm("to shut the audio DSP down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT SHUT THE AUDIO DSP DOWN: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		return false;
	}
	printf("adsp: %u: THE AUDIO DSP IS SHUT DOWN\n", step);
	need(&ipcc);
	wr(ipcc.base + IPCC_DISABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
	if (rails_asked) {
		rails(0);
		rails_asked = false;
	}
	return true;
}

/* ---- step 4: TrustZone takes the header ------------------------------------------------------------ */

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (image.segments == 0) {
		return false;
	}
	if (dsp_words(&words)) {
		show_words("the DSP has left words in the shared memory", &words);
		announce("ask TrustZone to shut down an audio DSP that a kernel before this one may have left running");
		if (!dsp_shutdown("it may be running")) {
			return false;
		}
		if (!stopped_by_its_word && !option("adsp_again")) {
			printf("adsp: %u: THE AUDIO DSP IS NOT STARTED AGAIN: it was shut down without having acknowledged a stop "
			    "(adsp_again=1 to try all the same)\n", step);
			return false;
		}
	} else {
		printf("adsp: %u: the DSP has left nothing in the shared memory: it has not run since the phone was started\n", step);
	}

	announce("hand the image's header to TrustZone to check its signature (image 1), in a page of ours");
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("adsp: %u: no memory\n", step);
		return false;
	}
	memcpy((void *)page, image.header, image.header_size);
	for (vm_offset_t line = page; line < page + PAGE_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	settle();
	result = scm("to take the audio DSP's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_ADSP, kvtophys(page), 0, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE THE HEADER: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("adsp: %u: TRUSTZONE ACCEPTS THE AUDIO DSP'S SIGNATURE FROM THIS KERNEL\n", step);

	announce("tell TrustZone where the image will be");
	result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_ADSP, adsp_memory, image.size, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE THE PLACE: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("adsp: %u: TrustZone takes the place: %#x bytes at %#x\n", step, image.size, adsp_memory);
	return true;
}

/* ---- step 5: the image, in the DSP's memory --------------------------------------------------------- */

static bool image_written;

static uint64_t
segment_word(unsigned s, uint32_t at)
{
	uint64_t word = 0;

	for (unsigned b = 0; b < 8 && at + b < image.segment[s].file_size; b++) {
		word |= (uint64_t)image.segment[s].file[at + b] << (8 * b);
	}
	return word;
}

static bool
step_image(void)
{
	volatile uint64_t *dsp_memory;
	uint64_t written = 0, cleared = 0, wrong = 0;

	if (image.segments == 0) {
		return false;
	}
	announce("put the image's segments into the audio DSP's memory, with zeroes where a segment is longer than its file, "
	    "and read them back");
	dsp_memory = (volatile uint64_t *)ml_io_map_unmappable(adsp_memory, ADSP_MEMORY_SIZE, VM_WIMG_WCOMB);
	snprintf(last_write, sizeof(last_write), "step %u wrote the image at %#x", step, adsp_memory);
	for (unsigned s = 0; s < image.segments; s++) {
		volatile uint64_t *to = dsp_memory + image.segment[s].at / 8;

		if ((image.segment[s].at | image.segment[s].memory_size) & 7) {
			printf("adsp: %u: a segment that does not begin and end at a multiple of eight bytes: not written\n", step);
			ml_io_unmap((vm_offset_t)dsp_memory, ADSP_MEMORY_SIZE);
			return false;
		}
		for (uint32_t i = 0; i < image.segment[s].memory_size; i += 8) {
			to[i / 8] = segment_word(s, i);
		}
		written += image.segment[s].file_size;
		cleared += image.segment[s].memory_size - image.segment[s].file_size;
	}
	settle();
	for (unsigned s = 0; s < image.segments; s++) {
		volatile uint64_t *from = dsp_memory + image.segment[s].at / 8;

		for (uint32_t i = 0; i < image.segment[s].memory_size; i += 8) {
			wrong += from[i / 8] != segment_word(s, i);
		}
	}
	printf("adsp: %u: %u segments, %llu bytes written and %llu cleared; read back, %llu words of eight bytes differ\n", step,
	    image.segments, written, cleared, wrong);
	settle();
	ml_io_unmap((vm_offset_t)dsp_memory, ADSP_MEMORY_SIZE);
	image_written = wrong == 0;
	/* zeta: the files were only needed until here (the header page was copied in step 4); give back their 15 MB. */
	zeta_adsp_firmware_release();
	image.segments = 0;
	return image_written;
}

/* ---- step 6: our SMP2P item ------------------------------------------------------------------------ */

static struct block smem_lock = { "shared memory's lock", 0x01f43000, 0x1000 };
#define LOCK_OWNER              0x000
#define LOCK_US                 1u

static bool
our_item_make(uint32_t partition)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (sizeof(struct smp2p) + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&smem_alloc_lock);
	need(&smem_lock);
	printf("adsp: %u: about to take the lock (%#x), write an entry for item %u with %u bytes behind it at the partition's mark, "
	    "move the mark by %u, and release the lock\n", step, smem_lock.phys + LOCK_OWNER, ITEM_SMP2P_OURS, item_size, need_bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock", step);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock.base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		printf("adsp: %u: THE LOCK IS HELD BY PROCESSOR %u AND STAYS SO FOR A SECOND: nothing is written\n", step, owner);
		lck_mtx_unlock(&smem_alloc_lock);
		return false;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		printf("adsp: %u: the partition's marks make no sense: nothing is written\n", step);
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.item == ITEM_SMP2P_OURS ||
		    entry.size > header.size) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		printf("adsp: %u: the partition's entries do not end at its mark (+%#x, the mark is +%#x), or the item has appeared: "
		    "nothing is written\n", step, at, header.free_uncached);
		goto out;
	}
	if (at + need_bytes > header.free_cached) {
		printf("adsp: %u: no room: %u bytes wanted, %u free: nothing is written\n", step, need_bytes, header.free_cached - at);
		goto out;
	}
	smem_poke(partition + at, SMEM_CANARY | ITEM_SMP2P_OURS << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - (uint32_t)sizeof(struct smp2p));
	smem_poke(partition + at + 12, 0);
	settle();
	smem_poke(partition + __builtin_offsetof(struct smem_partition, free_uncached), at + need_bytes);
	settle();
	made = true;
out:
	wr(smem_lock.base + LOCK_OWNER, 0);
	printf("adsp: %u: the lock is released (it reads %u)\n", step, rd(smem_lock.base + LOCK_OWNER));
	lck_mtx_unlock(&smem_alloc_lock);
	return made;
}

static void glink_reset(void);

static bool
step_our_item(void)
{
	struct smem_partition header;
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, partition, name[4] = { 0 };

	announce("look for an SMP2P item of ours (429) in our partition with the audio DSP, make it if there is none, and fill it in");
	partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("adsp: %u: there is no such partition\n", step);
		return false;
	}
	our_item = our_item_find();
	if (our_item != 0) {
		printf("adsp: %u: item %u is there, at %#lx: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	} else {
		if (!our_item_make(partition)) {
			return false;
		}
		our_item = our_item_find();
		if (our_item == 0) {
			printf("adsp: %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf("adsp: %u: item %u made, at %#lx\n", step, ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	}
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	settle();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_ADSP << 16);
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t word = 0; word < 4; word++) {
		smem_poke(our_item + SMP2P_AT_NAME(0) + 4 * word, name[word]);
	}
	smem_poke(our_item + SMP2P_AT_COUNTS, 16 | 1u << 16);
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	settle();
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	settle();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need(&ipcc);
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	if (!smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || smp2p_entry(&ours, OUR_ENTRY_STOP) < 0) {
		printf("adsp: %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	glink_reset();
	return true;
}

/* ---- step 7: the DSP, started ---------------------------------------------------------------------- */

static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, limit;
	uint32_t state = 0, rang, changes = 0, wait_seconds = 10;
	int32_t result;
	bool have, spoke = false, handed_over = false;

	if (!image_written) {
		printf("adsp: %u: the image is not in place\n", step);
		return false;
	}
	PE_parse_boot_argn("adsp_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	announce("listen for the audio DSP's doorbells, ask RPMh for its rails, tell the always-on processor that its image is "
	    "loaded, and ask TrustZone to authenticate the image and let the DSP out of reset");
	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == IPCC_LPASS; i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_GLINK);
	bzero(&doorbell, sizeof(doorbell));
	lck_mtx_lock(&dsp_lock);
	if (!rails(384)) {
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	rails_asked = true;
	if (!mailbox_send("{class: image, res: load_state, name: adsp, val: on}")) {
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	result = scm("to authenticate the audio DSP's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_ADSP, 0, 0,
	    &answer);
	doorbell.since = started = now_us();
	image_written = false;
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT START THE AUDIO DSP: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	printf("adsp: %u: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE AUDIO DSP OUT OF RESET; watching for %u s\n", step,
	    wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		spoke = spoke || doorbell.glink + doorbell.smp2p != 0;
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				printf("adsp: %u: THE AUDIO DSP SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started "
				    "it\n", step, state, (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				printf("adsp: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start: ours is "
				    "given back\n", step, (now - started) / 1000, (now - started) % 1000);
				lck_mtx_lock(&dsp_lock);
				if (rails_asked) {
					rails(0);
					rails_asked = false;
				}
				lck_mtx_unlock(&dsp_lock);
			}
			if (state & DSP_FATAL) {
				printf("adsp: %u: THE AUDIO DSP SAYS IT HAS GIVEN UP\n", step);
				show_crash_reason();
				break;
			}
		}
		sleep_us(200);
	}
	printf("adsp: %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u\n", step,
	    (now_us() - started) / 1000, doorbell.glink, doorbell.smp2p);
	show_partition();
	if (our_item != 0 && smem_peek(our_item, &words, sizeof(words))) {
		show_words("our item (429) now", &words);
	}
	if (state & DSP_FATAL) {
		return false;
	}
	if (ready_at == 0) {
		printf("adsp: %u: %s\n", step, spoke ? "THE AUDIO DSP RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE AUDIO DSP");
		show_crash_reason();
	}
	return ready_at != 0;
}

/* ---- GLINK and the battery manager ----------------------------------------------------------------- */

#include "ZetaAdspLink.inc"
/* ---- the steps, and their end ----------------------------------------------------------------------- */

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start, step_queues, step_link,
};

static void
steps_over(uint32_t done)
{
	lck_mtx_lock(&dsp_lock);
	if (dsp_started && done == last_step && keep) {
		tell("adsp: THE AUDIO DSP STAYS ON while the system runs%s\n", link_runs ? ", and the link with it" : "");
	} else if (dsp_started) {
		dsp_shutdown("the steps are over");
	}
	lck_mtx_unlock(&dsp_lock);
}

void
zeta_adsp_stop(void)
{
	battmgr_stop();
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		bool down = dsp_shutdown("the run is about to end");

		tell("adsp: the audio DSP is off: it %s, and TrustZone %s\n", stopped_by_its_word ? "stopped when asked" :
		    "DID NOT SAY IT HAD STOPPED", down ? "has shut it down" : "DID NOT SHUT IT DOWN");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* The same on a panic's way back to the loader: one processor, interrupts off, no lock, no sleep. */
void
zeta_adsp_quiesce(void)
{
	if (!dsp_started) {
		return;
	}
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}

static void
run_steps(void)
{
	uint32_t done = 0;

	for (step = 1; step <= last_step; step++) {
		if (!steps[step - 1]()) {
			printf("adsp: step %u: FAILED; the steps after it are not attempted\n", step);
			break;
		}
		printf("adsp: step %u: done\n", step);
		done = step;
	}
	step = done;
	new_from = STEPS + 1;
	steps_over(done);
	printf("adsp: over after step %u; %s\n", done, last_write);
}

static void
whole_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();

	run_steps();
	if (step == STEPS && dsp_started && link_runs) {
		tell("adsp: THE AUDIO DSP IS UP AND LINKED, %llu ms after the kernel began on it; it stays on\n", (now_us() - began) / 1000);
		battmgr_start();
	} else {
		tell("adsp: THE AUDIO DSP DID NOT COME UP: step %u failed (%s); see the kernel's own log for the steps\n", step + 1,
		    last_write);
	}
	thread_terminate(current_thread());
}

/* Called while the system starts (annibale_input.c), after the touch screen and GPU are set going. */
void
zeta_adsp_init(void)
{
	uint32_t on = 0;
	thread_t thread;
	uint64_t memory = 0;

	if (PE_parse_boot_argn("adsp_memory", &memory, sizeof(memory)) && memory != 0) {
		adsp_memory = (uint32_t)memory;
	}
	PE_parse_boot_argn("adsp_step", &last_step, sizeof(last_step));
	if (last_step == 0 && (!PE_parse_boot_argn("adsp", &on, sizeof(on)) || on != 1)) {
		return;
	}
	if (last_step == 0) {
		last_step = LAST_STEP;
		keep = true;
		quiet = !option("adsp_trace");
		pause_ms = 0;
		new_from = STEPS + 1;
		if (kernel_thread_start(whole_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("adsp: no thread: the audio DSP is not brought up\n");
			return;
		}
		thread_deallocate(thread);
		tell("adsp: the audio DSP is being brought up beside the system's start (adsp=1)\n");
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	keep = option("adsp_keep");
	new_from = last_step;
	PE_parse_boot_argn("adsp_new", &new_from, sizeof(new_from));
	PE_parse_boot_argn("adsp_pause", &pause_ms, sizeof(pause_ms));
	printf("adsp: steps up to %u; those from %u on are new and wait %u ms after each announcement\n", last_step, new_from,
	    pause_ms);
	run_steps();
	printf("adsp: the system goes on starting\n");
}

/* ---- zeta: the firmware files, and the kernel shell's entry --------------------------------------------- */

#define ZETA_ADSP_FILES         (MAX_SEGMENTS + 1)
static struct {
	uint8_t *data;
	vm_size_t size;
} zeta_files[ZETA_ADSP_FILES];
static unsigned zeta_file_count;

static void
zeta_adsp_firmware_release(void)
{
	for (unsigned i = 0; i < zeta_file_count; i++) {
		kfree_data(zeta_files[i].data, zeta_files[i].size);
		zeta_files[i].data = NULL;
	}
	zeta_file_count = 0;
	image.header = NULL;
	image.header_size = 0;
}

/* Reads ZETA_ADSP_FW_DIR<name> whole into the kernel heap (kept until zeta_adsp_firmware_release). */
static const uint8_t *
zeta_adsp_firmware(const char *name, uint64_t *size)
{
	char path[96];
	vfs_context_t context;
	vnode_t vp = NULLVP;
	off_t length = 0;
	uint8_t *data;
	int error, resid = 0;

	*size = 0;
	if (zeta_file_count >= ZETA_ADSP_FILES) {
		printf("adsp: %u: more than %u firmware files asked for\n", step, ZETA_ADSP_FILES);
		return NULL;
	}
	snprintf(path, sizeof(path), ZETA_ADSP_FW_DIR "%s", name);
	context = vfs_context_create(NULL);
	error = vnode_open(path, FREAD, 0, 0, &vp, context);
	if (error != 0) {
		printf("adsp: %u: %s: open error %d\n", step, path, error);
		vfs_context_rele(context);
		return NULL;
	}
	error = vnode_size(vp, &length, context);
	if (error != 0 || length <= 0 || length > 16 * 1024 * 1024) {
		printf("adsp: %u: %s: size %lld (error %d)\n", step, path, (long long)length, error);
		vnode_close(vp, FREAD, context);
		vfs_context_rele(context);
		return NULL;
	}
	data = kalloc_data((vm_size_t)length, Z_WAITOK);
	if (data == NULL) {
		printf("adsp: %u: %s: no %lld bytes of kernel memory\n", step, path, (long long)length);
		vnode_close(vp, FREAD, context);
		vfs_context_rele(context);
		return NULL;
	}
	for (off_t done = 0; done < length && error == 0;) {
		int want = (int)(length - done > (1 << 20) ? (1 << 20) : length - done);

		error = vn_rdwr(UIO_READ, vp, (caddr_t)(data + done), want, done, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(context),
		    &resid, vfs_context_proc(context));
		if (error == 0 && resid == want) {
			error = EIO;
		}
		done += want - resid;
	}
	vnode_close(vp, FREAD, context);
	vfs_context_rele(context);
	if (error != 0) {
		printf("adsp: %u: %s: read error %d\n", step, path, error);
		kfree_data(data, (vm_size_t)length);
		return NULL;
	}
	zeta_files[zeta_file_count].data = data;
	zeta_files[zeta_file_count].size = (vm_size_t)length;
	zeta_file_count++;
	*size = (uint64_t)length;
	return data;
}

static volatile bool zeta_running;

static void
zeta_steps_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();

	run_steps();
	if (last_step == STEPS && step == STEPS && dsp_started && link_runs) {
		tell("adsp: THE AUDIO DSP IS UP AND LINKED, %llu ms after the shell asked; it stays on\n", (now_us() - began) / 1000);
		battmgr_start();
	} else if (last_step == STEPS) {
		tell("adsp: THE AUDIO DSP DID NOT COME UP: step %u failed (%s)\n", step + 1, last_write);
	}
	zeta_running = false;
	thread_terminate(current_thread());
}

/*
 * The kernel shell's "adsp" (kits/zeta/ZetaShell.c), so the steps are run on a live boot one stage at a time:
 *   adsp N        run steps 1..N (N < 9 shuts the DSP down again after, unless "adsp keep" was given first)
 *   adsp          all nine, the DSP and the link stay up, the battery manager is asked every battmgr_ms
 *   adsp keep     keep the DSP up after a partial run
 *   adsp stop     the battery manager, then the DSP, off
 *   adsp status   what has been done
 *   adsp ask OPCODE BATTERY PROPERTY [VALUE]   one question to the battery manager
 *   adsp port [COMMAND]   the USB-C port's state, or one UCSI command to it
 * Output: the kernel log (the USB log capture), lines beginning "adsp:" and "battmgr:".
 */
int
zeta_adsp_shell(int argc, char **argv)
{
	thread_t thread;
	uint32_t n = STEPS;

	if (argc >= 2 && strcmp(argv[1], "stop") == 0) {
		zeta_adsp_stop();
		return 0;
	}
	if (argc >= 2 && strcmp(argv[1], "keep") == 0) {
		keep = true;
		printf("adsp: the DSP will be kept up after a partial run\n");
		return 0;
	}
	if (argc >= 5 && strcmp(argv[1], "ask") == 0) {
		battmgr_asked.opcode = (uint32_t)strtoul(argv[2], NULL, 0);
		for (int i = 0; i < 3; i++) {
			battmgr_asked.words[i] = argc > 3 + i ? (uint32_t)strtoul(argv[3 + i], NULL, 0) : 0;
		}
		battmgr_asked.wanted = true;
		for (unsigned ms = 0; ms < 4000 && battmgr_asked.wanted; ms += 10) {
			sleep_ms(10);
		}
		return battmgr_asked.wanted ? ETIMEDOUT : 0;
	}
	if (argc >= 2 && strcmp(argv[1], "port") == 0) {
		if (argc == 2) {
			port_tell();
			return 0;
		}
		ucsi_asked = strtouq(argv[2], NULL, 0);
		for (unsigned ms = 0; ms < 8000 && ucsi_asked != 0; ms += 10) {
			sleep_ms(10);
		}
		return ucsi_asked != 0 ? ETIMEDOUT : 0;
	}
	if (argc >= 2 && strcmp(argv[1], "status") == 0) {
		printf("adsp: step %u, started %d, link %d, running %d, %u firmware files held; %s\n", step, dsp_started, link_runs,
		    zeta_running, zeta_file_count, last_write);
		return 0;
	}
	if (argc >= 2) {
		n = (uint32_t)strtoul(argv[1], NULL, 0);
		if (n == 0 || n > STEPS) {
			printf("adsp: usage: adsp [1..%u] | keep | stop | status\n", STEPS);
			return EINVAL;
		}
	}
	if (zeta_running) {
		printf("adsp: a run is going on\n");
		return EBUSY;
	}
	if (dsp_started) {
		printf("adsp: the DSP is up from an earlier run: \"adsp stop\" first\n");
		return EBUSY;
	}
	last_step = n;
	if (n == STEPS) {
		keep = true;
	}
	quiet = false;
	pause_ms = 0;
	new_from = STEPS + 1;
	zeta_running = true;
	if (kernel_thread_start(zeta_steps_thread, NULL, &thread) != KERN_SUCCESS) {
		zeta_running = false;
		printf("adsp: no thread\n");
		return ENOMEM;
	}
	thread_deallocate(thread);
	printf("adsp: steps 1..%u started (%s)\n", n, keep ? "the DSP stays up" : "the DSP is shut down after");
	return 0;
}
