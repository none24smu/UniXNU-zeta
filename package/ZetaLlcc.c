/*
 * Surface Duo 2 (zeta): the system cache between everything on the chip and its memory.
 *
 * No firmware before this kernel sets it up: every slice comes with no capacity, so the CPU, the GPU and the display all go to the
 * DRAM for each access. This writes the table of the stock kernel (msm-5.4 drivers/soc/qcom/llcc-lahaina.c) the way its driver does
 * (llcc-slice.c, "qcom,llcc-v2" with cap-based-alloc-and-pwr-collapse: vendor/qcom devicetree lahaina.dtsi, cache-controller@9200000),
 * turns on the slices that driver turns on, and the two the stock GPU driver asks for (adreno_a6xx.c a6xx_llc_configure_*): the
 * GPU's own and its page walks'. The GPU names its slice itself when it starts (GpuPowerProbe.cpp). zeta-llcc=0 leaves it off.
 */
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <libkern/OSAtomic.h>
#include <stdbool.h>
#include <stdint.h>

extern int printf(const char *, ...);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IODelay(unsigned int microseconds);

#define LLCC_BASE       0x9200000ull
#define LLCC_BROADCAST  0x9600000ull
#define LLCC_WINDOW     0x40000
#define COMMON_STATUS0  0x3000c         /* bits 28..31: banks */
#define ATTR0(n)        (0x21000 + 8 * (n))
#define ATTR1(n)        (0x21004 + 8 * (n))
#define DIS_CAP_ALLOC   0x21f00
#define PCB_ACT         0x21f04
#define WRSC_EN         0x21f20
#define ACT_CTRL(n)     (0x1000 * (n))
#define STATUS(n)       (4 + 0x1000 * (n))

static const struct slice {
	uint8_t id, priority, fixed, tcm, write, retain, on;
	uint16_t kib, bonus, reserved;
} slices[] = {
	{1, 1, 1, 0, 0, 1, 1, 3072, 0xfff, 0},          /* the CPU */
	{2, 3, 1, 0, 0, 1, 0, 512, 0xfff, 0},           /* video */
	{6, 1, 1, 0, 0, 0, 0, 1024, 0xfff, 0},          /* audio */
	{7, 3, 0, 0, 0, 1, 0, 1024, 0xfff, 0},          /* modem */
	{9, 1, 1, 0, 0, 1, 0, 1024, 0xfff, 0},
	{10, 1, 1, 0, 0, 1, 0, 3072, 0xfff, 0},         /* compute */
	{11, 1, 1, 0, 0, 1, 1, 1024, 0xfff, 0},         /* the GPU's page walks */
	{12, 1, 0, 0, 1, 1, 1, 1024, 0xfff, 0},         /* the GPU */
	{13, 1, 1, 0, 0, 0, 1, 1024, 0xfff, 0},         /* the other devices' page walks */
	{16, 2, 1, 0, 0, 1, 0, 3072, 0xfff, 0},         /* the display */
	{21, 0, 1, 0, 0, 1, 0, 1024, 0xf, 0},
	{22, 1, 1, 0, 0, 1, 0, 1024, 0xfff, 0},
	{28, 3, 1, 0, 0, 1, 0, 512, 0xfff, 0},
	{29, 1, 1, 0, 0, 1, 0, 256, 0xf, 0},
	{30, 3, 1, 1, 0, 1, 0, 1024, 0, 1},
	{31, 1, 1, 0, 0, 0, 1, 512, 0xfff, 0},          /* the write cache */
	{17, 1, 0, 0, 0, 1, 0, 512, 0xfff, 0},
	{3, 1, 1, 0, 0, 1, 0, 1024, 0xfff, 0},
	{5, 1, 1, 0, 0, 0, 1, 512, 0xfff, 0},           /* the CPU's page walks */
};

static volatile uint32_t llcc_state;                /* 0 not tried, 1 at work, 2 on, 3 off */

static inline void
put(vm_offset_t base, uint32_t at, uint32_t value)
{
	*(volatile uint32_t *)(base + at) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* Sets the cache up on the first call; true when it is on. */
bool
zeta_llcc_start(void)
{
	unsigned on = 1, slow = 0;
	uint32_t write = 0, retain = 0;

	if (!OSCompareAndSwap(0, 1, &llcc_state)) {
		for (unsigned i = 0; llcc_state == 1 && i < 10000; ++i) {
			IODelay(1);
		}
		return llcc_state == 2;
	}
	PE_parse_boot_argn("zeta-llcc", &on, sizeof(on));
	const vm_offset_t one = on ? ml_io_map(LLCC_BASE, LLCC_WINDOW) : 0;
	const vm_offset_t all = one ? ml_io_map(LLCC_BROADCAST, LLCC_WINDOW) : 0;
	const uint32_t banks = one ? *(volatile uint32_t *)(one + COMMON_STATUS0) >> 28 : 0;
	if (!all || !banks) {
		printf("zeta-llcc: %s\n", on ? "no cache found" : "left off");
		llcc_state = 3;
		return false;
	}
	for (unsigned i = 0; i < sizeof(slices) / sizeof(slices[0]); ++i) {
		const struct slice *s = &slices[i];
		put(all, ATTR1(s->id), s->tcm | (uint32_t)s->fixed << 3 | (uint32_t)s->priority << 4 |
		    (s->kib * 1024u / banks / 64) << 16);
		put(all, ATTR0(s->id), s->reserved | (uint32_t)s->bonus << 16);
		write |= (uint32_t)s->write << s->id;
		retain |= (uint32_t)s->retain << s->id;
	}
	put(all, WRSC_EN, write);
	put(all, DIS_CAP_ALLOC, 0);
	put(all, PCB_ACT, retain);
	for (unsigned i = 0; i < sizeof(slices) / sizeof(slices[0]); ++i) {
		if (!slices[i].on) {
			continue;
		}
		put(all, ACT_CTRL(slices[i].id), 3);
		put(all, ACT_CTRL(slices[i].id), 2);
		unsigned wait = 0;
		while ((*(volatile uint32_t *)(all + STATUS(slices[i].id)) & 2) && ++wait < 100) {
			IODelay(1);
		}
		slow += wait == 100;
	}
	printf("zeta-llcc: %u banks set up, %u slices late\n", banks, slow);
	llcc_state = 2;
	return true;
}
