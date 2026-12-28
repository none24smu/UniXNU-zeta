/*
 * `cpu sample <ms> [pid]` of the kernel shell: what every core runs, looked at once a millisecond.
 *
 * A cross call interrupts the cores. Each notes the program and thread it was in, the interrupted kernel stack (XNU's own
 * backtrace) and the program's stack, following the frame pointers. The program's memory is read only where the core's own
 * translation finds it mapped, so nothing can fault in the interrupt. Cores in the idle thread are counted, not listed.
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <kern/backtrace.h>
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <mach/arm/thread_status.h>
#include <stdint.h>
#include <string.h>

#define CORES           8
#define CORE_WORDS      65536u          /* 512 KiB a core */
#define KERNEL_FRAMES   10u
#define USER_FRAMES     110u            /* deep enough for a layout pass of UIKit inside SpringBoard */
#define ADDRESS_BITS    0x0000007fffffffffull   /* without the pointer signature */

extern unsigned int cpu_broadcast_xcall_simple(boolean_t, void (*)(void *), void *);
extern int cpu_number(void);
extern uint64_t mach_absolute_time(void);
extern int proc_selfpid(void);
extern struct arm_saved_state *find_user_regs(thread_t);
extern uint64_t mmu_uvtop(vm_offset_t);
extern unsigned long long ml_phys_read_double_64(uint64_t);
extern void *IOMallocData(vm_size_t);
extern void IOFreeData(void *, vm_size_t);
extern void IOSleep(unsigned int);
extern int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
extern void zeta_shell_line(const char *, ...) __attribute__((format(printf, 1, 2)));

static uint64_t *words;
static uint32_t used[CORES], looked[CORES], idle[CORES], lost[CORES];
static int wanted;

static int
user_word(uint64_t address, uint64_t *value)
{
	const uint64_t physical = (address & 7) || address < 0x4000 ? 0 : mmu_uvtop((vm_offset_t)address);

	if (!physical) {
		return 0;
	}
	*value = ml_phys_read_double_64(physical);
	return 1;
}

static void
look(__unused void *parameter)
{
	const int core = cpu_number();
	const thread_t thread = current_thread();
	const int pid = proc_selfpid();
	uint64_t *out, fp, next, lr;
	uintptr_t kernel[KERNEL_FRAMES];
	backtrace_info_t info = BTI_NONE;
	struct backtrace_control control = BTCTL_INIT;
	struct arm_saved_state *state;
	uint32_t kernel_frames, user_frames = 0;

	if (core < 0 || core >= CORES || !words) {
		return;
	}
	looked[core]++;
	if (pid == 0 && wanted != 0) {
		idle[core]++;
		return;
	}
	if (wanted > 0 && pid != wanted) {
		return;
	}
	if (used[core] + 2 + KERNEL_FRAMES + USER_FRAMES > CORE_WORDS) {
		lost[core]++;
		return;
	}
	out = words + (size_t)core * CORE_WORDS + used[core];
	control.btc_flags = BTF_KERN_INTERRUPTED;
	kernel_frames = backtrace(kernel, KERNEL_FRAMES, &control, &info);
	if (kernel_frames > KERNEL_FRAMES) {
		kernel_frames = KERNEL_FRAMES;
	}
	memcpy(out + 2, kernel, kernel_frames * sizeof *out);
	if (pid && (state = find_user_regs(thread))) {
		uint64_t *user = out + 2 + kernel_frames;
		user[user_frames++] = get_saved_state_pc(state) & ADDRESS_BITS;
		user[user_frames++] = get_saved_state_lr(state) & ADDRESS_BITS;
		for (fp = get_saved_state_fp(state); user_frames < USER_FRAMES; fp = next) {
			fp &= ADDRESS_BITS;
			if (!user_word(fp, &next) || !user_word(fp + 8, &lr) || !(lr &= ADDRESS_BITS)) {
				break;
			}
			user[user_frames++] = lr;
			if ((next & ADDRESS_BITS) <= fp) {
				break;
			}
		}
	}
	out[0] = (uint64_t)(uint32_t)pid << 32 | kernel_frames << 8 | user_frames;
	out[1] = thread_tid(thread);
	used[core] += 2 + kernel_frames + user_frames;
}

/* Who runs on a core at this moment (ZetaPace.inc): 0 for nobody. */
static struct {int core, pid; uint64_t tid, pc, lr;} who;
static void
look_who(__unused void *parameter)
{
	struct arm_saved_state *state;

	if (cpu_number() != who.core) {
		return;
	}
	who.pid = proc_selfpid();
	who.tid = thread_tid(current_thread());
	if (who.pid && (state = find_user_regs(current_thread()))) {
		who.pc = get_saved_state_pc(state) & ADDRESS_BITS;
		who.lr = get_saved_state_lr(state) & ADDRESS_BITS;
	}
}
int zeta_core_who(unsigned core, char *text, size_t size);
int
zeta_core_who(unsigned core, char *text, size_t size)
{
	char name[33] = "";

	who.core = (int)core; who.pid = -1; who.pc = who.lr = who.tid = 0;
	cpu_broadcast_xcall_simple(TRUE, look_who, NULL);
	if (who.pid < 0) {
		return 0;
	}
	proc_name(who.pid, name, sizeof name);
	snprintf(text, size, "%s[%d] thread %llx at %llx from %llx", name, who.pid, who.tid, who.pc, who.lr);
	return 1;
}

/*
 * A finger for the recording it is made in: `x,y` or `x,y,x2,y2,ms` in the digitizer's 0..32767, called when the recording has
 * begun, so that the time from the touch to its first picture is in it. 0 when the words are not a finger.
 */
extern void native_touch_finger(int, int, int, int, unsigned int) __attribute__((weak_import));   // TouchProbe.cpp
extern void kernel_debug(uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

struct finger {int at[5];};

static int
finger_read(const char *words_of_it, struct finger *finger)
{
	int count = 0;
	for (const char *c = words_of_it; count < 5; c++) {
		int value = 0;
		if (*c < '0' || *c > '9') {
			return 0;
		}
		for (; *c >= '0' && *c <= '9'; c++) {
			value = value * 10 + (*c - '0');
			if (value > 32767) {
				return 0;
			}
		}
		finger->at[count++] = value;
		if (!*c) {
			break;
		}
		if (*c != ',') {
			return 0;
		}
	}
	if (count == 2) {
		finger->at[2] = finger->at[0]; finger->at[3] = finger->at[1]; finger->at[4] = 80;
		return 1;
	}
	return count == 5;
}

static void
finger_thread(void *context, __unused wait_result_t result)
{
	const struct finger *finger = context;
	kernel_debug(0xa0030004, 1, 0, 0, 0, 0);
	native_touch_finger(finger->at[0], finger->at[1], finger->at[2], finger->at[3], (unsigned int)finger->at[4]);
	kernel_debug(0xa0030004, 0, 0, 0, 0, 0);
}

static int
finger_begin(const char *words_of_it)
{
	static struct finger finger;   /* the shell runs one command at a time */
	thread_t thread;
	if (!words_of_it) {
		return 0;
	}
	if (!native_touch_finger || !finger_read(words_of_it, &finger)) {
		return EINVAL;
	}
	if (kernel_thread_start(finger_thread, &finger, &thread) != KERN_SUCCESS) {
		return ENOMEM;
	}
	thread_deallocate(thread);
	return 0;
}

int
zeta_cpu_sample(unsigned int ms, int pid, const char *touch)
{
	const vm_size_t size = (vm_size_t)CORES * CORE_WORDS * sizeof *words;

	if (!ms || ms > 20000 || words) {
		return EINVAL;
	}
	words = IOMallocData(size);
	if (!words) {
		return ENOMEM;
	}
	bzero(used, sizeof used); bzero(looked, sizeof looked); bzero(idle, sizeof idle); bzero(lost, sizeof lost);
	wanted = pid;
	const int touched = finger_begin(touch);
	if (touched) {
		zeta_shell_line("no finger: error %d", touched);
	}
	for (unsigned int i = 0; i < ms; i++) {
		cpu_broadcast_xcall_simple(FALSE, look, NULL);
		IOSleep(1);
	}
	for (int core = 0; core < CORES; core++) {
		zeta_shell_line("core %d looked %u idle %u lost %u", core, looked[core], idle[core], lost[core]);
		for (uint32_t at = 0; at < used[core];) {
			const uint64_t *row = words + (size_t)core * CORE_WORDS + at;
			const uint32_t kernel_frames = row[0] >> 8 & 0xff, frames = kernel_frames + (row[0] & 0xff);
			char line[700];
			int length = snprintf(line, sizeof line, "S %u %llu", (uint32_t)(row[0] >> 32), row[1]);
			for (uint32_t i = 0; i < frames; i++) {
				if (length > 660) {   /* a long stack goes on in lines that begin with + */
					zeta_shell_line("%s", line);
					length = snprintf(line, sizeof line, "+");
				}
				length += snprintf(line + length, sizeof line - (size_t)length, "%s%llx",
				    i == kernel_frames ? " | " : " ", row[2 + i]);
			}
			zeta_shell_line("%s", line);
			at += 2 + frames;
		}
	}
	uint64_t *done = words;
	words = NULL;
	IOFreeData(done, size);
	return 0;
}

/*
 * `trace <ms> <events> <filter> <file> [x,y[,x2,y2,ms]]`: XNU's event recorder (kdebug) for that long, into a file of ktrace's own format. The
 * filter names classes and subclasses, `C0x31,S0x140,C0xa0`: QuartzCore's marks, the scheduler's, and this phone's GPU and
 * display (0xa001, 0xa002). A file is written with the names of the threads.
 */
extern void kdebug_trace_start(unsigned int, const char *, unsigned int);
extern void kdbg_dump_trace_to_file(const char *, boolean_t);
int zeta_trace(unsigned int ms, unsigned int events, const char *filter, const char *path, const char *touch);

int
zeta_trace(unsigned int ms, unsigned int events, const char *filter, const char *path, const char *touch)
{
	if (ms < 1 || ms > 20000 || events < 1000 || events > 4000000 || path[0] != '/') {
		return EINVAL;
	}
	kdebug_trace_start(events, filter, 0);
	const int touched = finger_begin(touch);
	if (touched) {
		zeta_shell_line("no finger: error %d", touched);
	}
	IOSleep(ms);
	kdbg_dump_trace_to_file(path, FALSE);
	zeta_shell_line("events of %u ms -> %s", ms, path);
	return 0;
}

/*
 * `cpu count <ms> <user|all> <event> [event…]`: the hardware counters of every core over that long. Cycles and, on up to six
 * more counters, any events of the Arm architecture (hexadecimal, e.g. 8 instructions, 23 and 24 cycles without an instruction
 * from the front or for the back end, 34 and 35 page table walks). Cycles count only while a core runs.
 */
#define COUNTS 6
static uint64_t counted[CORES][COUNTS + 1];
static uint32_t count_events[COUNTS], count_number, count_filter;

static inline void
count_select(uint32_t at)
{
	__asm__ volatile ("msr pmselr_el0, %0\n isb" : : "r"((uint64_t)at));
}

static void
count_begin(__unused void *parameter)
{
	for (uint32_t i = 0; i < count_number; i++) {
		count_select(i);
		__asm__ volatile ("msr pmxevtyper_el0, %0" : : "r"((uint64_t)(count_events[i] | count_filter)));
	}
	__asm__ volatile ("msr pmccfiltr_el0, %0" : : "r"((uint64_t)count_filter));
	/* enable, both resets, 64-bit cycles */
	__asm__ volatile ("msr pmintenclr_el1, %0\n msr pmcntenset_el0, %1\n msr pmcr_el0, %2\n isb" : :
	    "r"((uint64_t)0xffffffff), "r"((uint64_t)(1u << 31 | ((1u << count_number) - 1))), "r"((uint64_t)0x47));
}

static void
count_end(__unused void *parameter)
{
	const int core = cpu_number();
	uint64_t value;

	__asm__ volatile ("isb\n msr pmcr_el0, %0\n isb" : : "r"((uint64_t)0x40));
	if (core < 0 || core >= CORES) {
		return;
	}
	__asm__ volatile ("mrs %0, pmccntr_el0" : "=r"(value));
	counted[core][0] = value;
	for (uint32_t i = 0; i < count_number; i++) {
		count_select(i);
		__asm__ volatile ("mrs %0, pmxevcntr_el0" : "=r"(value));
		counted[core][i + 1] = (uint32_t)value;
	}
}

int zeta_cpu_count(unsigned int ms, int user, const uint32_t *events, unsigned int number);

int
zeta_cpu_count(unsigned int ms, int user, const uint32_t *events, unsigned int number)
{
	if (!ms || ms > 20000 || number > COUNTS) {
		return EINVAL;
	}
	bzero(counted, sizeof counted);
	memcpy(count_events, events, number * sizeof *events);
	count_number = number;
	count_filter = user ? 1u << 31 : 0;
	cpu_broadcast_xcall_simple(TRUE, count_begin, NULL);
	IOSleep(ms);
	cpu_broadcast_xcall_simple(TRUE, count_end, NULL);
	for (int core = 0; core < CORES; core++) {
		char line[240];
		int length = snprintf(line, sizeof line, "core %d cycles %llu", core, counted[core][0]);
		for (uint32_t i = 0; i < number; i++) {
			length += snprintf(line + length, sizeof line - (size_t)length, " %x:%llu", events[i], counted[core][i + 1]);
		}
		zeta_shell_line("%s", line);
	}
	return 0;
}

/*
 * `cpu cache <core> [megabytes]`: how long one read takes on that core when the memory in use grows, each read waiting for the one
 * before it. The steps show the size and the speed of every cache level as the core really has it. The lines of a page are
 * visited in a scattered order, and the pages in another, so that neither the prefetcher nor the page tables are what is measured.
 */
extern processor_t cpu_to_processor(int);
extern processor_t thread_bind(processor_t);
int zeta_cpu_cache(int core, unsigned int megabytes);

#define LINE 64u
#define PAGE (16384u / LINE)

int
zeta_cpu_cache(int core, unsigned int megabytes)
{
	if (core < 0 || core >= CORES || megabytes < 1 || megabytes > 64) {
		return EINVAL;
	}
	const vm_size_t size = (vm_size_t)megabytes << 20;
	uint8_t *memory = IOMallocData(size);
	if (!memory) {
		return ENOMEM;
	}
	const processor_t before = thread_bind(cpu_to_processor(core));
	IOSleep(2);
	for (vm_size_t span = 16384; span <= size; span <<= 1) {
		const uint32_t pages = (uint32_t)(span / 16384);
		uint64_t at = 0, best = ~0ull;
		/* page p, line l -> the next page in the page order, the line order moved on after a round over all pages */
		for (uint32_t l = 0; l < PAGE; l++) {
			for (uint32_t p = 0; p < pages; p++) {
				const uint32_t from = p * 0x9e5u % pages, to = (p + 1) % pages * 0x9e5u % pages;
				const uint32_t line = (l * 0x53u + from * 7u) % PAGE;
				const uint32_t next = ((p + 1 == pages ? l + 1 : l) * 0x53u + to * 7u) % PAGE;
				*(uint64_t *)(void *)(memory + (vm_size_t)from * 16384 + line * LINE) = (uint64_t)to * 16384 + next * LINE;
			}
		}
		const uint32_t steps = span < (1u << 20) ? 1u << 17 : 1u << 18;
		for (int round = 0; round < 4; round++) {
			const uint64_t begun = mach_absolute_time();
			for (uint32_t i = 0; i < steps; i++) {
				at = *(volatile uint64_t *)(void *)(memory + at);
			}
			const uint64_t took = mach_absolute_time() - begun;
			best = took < best ? took : best;
		}
		/* 19.2 MHz: 10000/192 ns a tick */
		const uint64_t tenths = best * 100000 / 192 / steps;
		zeta_shell_line("core %d %6llu KiB %4llu.%llu ns a read%s", core, (uint64_t)span >> 10, tenths / 10, tenths % 10, at == ~0ull ? "!" : "");
	}
	thread_bind(before);
	IOFreeData(memory, size);
	return 0;
}
