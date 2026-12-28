/*
 * Surface Duo 2 (zeta): what the kernel does when it stops. A panic goes to the flash (ZetaFlash.cpp), as the reset clears the memory, and
 * the next start tells it on the USB log as "zeta-last:". Before the flash is there it goes out on the USB log at once: the ordinary panic
 * stops the other cores first, one of which may hold the USB driver for good. Restart and power off are the firmware's PSCI calls.
 */
#include <IOKit/IOPlatformExpert.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <string.h>
#include <sys/msgbuf.h>
#include <sys/systm.h>

extern bool zeta_flash_last_words(const char *report, uint32_t length, const char *ring, uint32_t ring_size, uint32_t ring_at);
extern void (*zeta_panic_recorder)(const char *format, va_list *arguments, unsigned long caller);      /* debug.c */
extern int (*PE_halt_restart)(unsigned int type);

static int
halt_restart(unsigned int type)
{
	if (type != kPEHaltCPU && type != kPERestartCPU && type != kPEPanicRestartCPU) {
		return 0;
	}
	extern void (*zeta_before_reset)(void);
	if (zeta_before_reset) {
		zeta_before_reset();
	}
	register uint64_t x0 __asm__("x0") = type == kPEHaltCPU ? 0x84000008 : 0x84000009;
	__asm__ volatile ("dsb sy\nsmc #0" : "+r" (x0) :: "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
	    "x14", "x15", "x16", "x17", "memory");
	return -1;
}

extern void unixnu_dwc3_put(uint8_t byte);
extern void unixnu_dwc3_poll(void);

static uint64_t
ticks(void)
{
	uint64_t now;
	__asm__ volatile ("isb\nmrs %0, cntvct_el0" : "=r" (now));
	return now;
}

static void
tell(const char *text)
{
	uint64_t frequency, end;

	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (frequency));
	for (const char *line = "\nzeta-last: now: "; *line; line++) {
		unixnu_dwc3_put((uint8_t)*line);
	}
	for (; *text; text++) {
		unixnu_dwc3_put((uint8_t)*text);
	}
	unixnu_dwc3_put('\n');
	end = ticks() + frequency * 2;
	while (ticks() < end) {
		unixnu_dwc3_poll();
	}
}

static void
record(const char *format, va_list *arguments, unsigned long caller)
{
	static char text[2000];
	static volatile int once;
	const uint64_t *frame = __builtin_frame_address(0);
	va_list copy;
	size_t n;

	if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	const boolean_t before = ml_set_interrupts_enabled(FALSE);
	va_copy(copy, *arguments);
	vsnprintf(text, 1200, format, copy);
	va_end(copy);
	n = strlen(text);
	n += (size_t)snprintf(text + n, 100, "\ncpu %d caller %lx", cpu_number(), caller);
	for (int i = 0; i < 24 && frame && !((uintptr_t)frame & 7) && (uintptr_t)frame >> 40 == 0xffffff; i++) {
		n += (size_t)snprintf(text + n, 24, "%c%llx", i % 6 ? ' ' : '\n', frame[1]);
		if (frame[0] <= (uintptr_t)frame || frame[0] - (uintptr_t)frame > 32768) {
			break;
		}
		frame = (const uint64_t *)frame[0];
	}
	if (zeta_flash_last_words(text, (uint32_t)n, msgbufp->msg_bufc, (uint32_t)msgbufp->msg_size, (uint32_t)msgbufp->msg_bufx)) {
		(void)halt_restart(kPEPanicRestartCPU);
	}
	/* no disk yet: say it here; the ordinary panic goes on, and the watchdog resets the phone */
	tell(text);
	ml_set_interrupts_enabled(before);
}

void
zeta_panic_start(void)
{
	zeta_panic_recorder = record;
	PE_halt_restart = halt_restart;
}
