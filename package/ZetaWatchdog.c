/*
 * Surface Duo 2 (zeta): a phone that stops must return to the bootloader by itself.
 *
 * The firmware starts the watchdog the hypervisor keeps for this OS (uefi-zeta StartRecovery.h, 60 s) and sets the bootloader
 * reboot reason. This thread pets it, as the stock hh_virt_wdt.ko does, so a hang of the firmware, of the kernel's start or of the
 * running kernel resets the phone. With older firmware the watchdog is off and stays off. zeta-watchdog=0 turns it off.
 */
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include "ZetaScm.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern void IOSleep(unsigned int milliseconds);
extern int printf(const char *, ...);

#define WATCHDOG_CONTROL        0x86000005      /* 3 on, 2 off */
#define WATCHDOG_STATUS         0x86000006      /* result 1, bit 0: on */
#define WATCHDOG_PET            0x86000007

static uint64_t
watchdog_call(uint64_t function, uint64_t argument, uint64_t *value)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = argument;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) :: "x4", "x5", "x6", "x7", "x8", "x9", "x10",
	    "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	if (value) {
		*value = x1;
	}
	return x0;
}

static void
watchdog_thread(void *parameter, wait_result_t result)
{
	(void)parameter;
	(void)result;
	for (;;) {
		watchdog_call(WATCHDOG_PET, 0, NULL);
		zeta_scm_report();
		IOSleep(5000);
	}
}

void
zeta_watchdog_start(void)
{
	uint64_t state = 0;
	const uint64_t status = watchdog_call(WATCHDOG_STATUS, 0, &state);
	thread_t thread;
	unsigned on = 1;

	PE_parse_boot_argn("zeta-watchdog", &on, sizeof(on));
	printf("zeta-watchdog: status %llu, %s\n", status, (state & 1) ? "on, 60 s" : "off");
	if (status || !(state & 1)) {
		return;
	}
	if (!on) {
		printf("zeta-watchdog: turned off, result %llu\n", watchdog_call(WATCHDOG_CONTROL, 2, NULL));
		return;
	}
	if (kernel_thread_start(watchdog_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
