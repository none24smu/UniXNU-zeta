/*
 * Surface Duo 2 (zeta): the calls to TrustZone, as the stock kernel makes them (msm-5.4 qcom_scm-smc.c).
 *
 * TrustZone answers 1 when an interrupt of this OS stopped the call; it must then be continued with the session it gave in x6, however
 * often that happens, and no other call may start before it ends: the next one would never return. The audio DSP's start gave up after
 * 100 interruptions, and the GPU's start, the next caller, then waited until the watchdog reset the phone (3 of 155 starts).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include "ZetaScm.h"

extern void IOSleep(unsigned int milliseconds);
extern int printf(const char *, ...);

#define SCM_INTERRUPTED 1
#define SCM_BUSY        (-12)           /* QCOM_SCM_V2_EBUSY: 20 times, 30 ms apart */

static LCK_GRP_DECLARE(scm_group, "zeta-scm");
static LCK_MTX_DECLARE(scm_lock, &scm_group);
static _Atomic uint64_t scm_open;       /* the call in work, 0 for none */
static _Atomic uint64_t scm_since;
static _Atomic uint32_t scm_resumes;

static uint64_t
now_ms(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000;
}

int64_t
zeta_scm_call(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	uint64_t call = function, session = 0, began;
	uint32_t resumes = 0, busy = 0;
	int64_t result;

	lck_mtx_lock(&scm_lock);
	began = now_ms();
	os_atomic_store(&scm_since, began, relaxed);
	os_atomic_store(&scm_resumes, 0, relaxed);
	os_atomic_store(&scm_open, function, relaxed);
	for (;;) {
		register uint64_t x0 __asm__("x0") = call;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = 0;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		if (x0 == SCM_INTERRUPTED) {
			call = SCM_INTERRUPTED;
			session = x6;
			os_atomic_store(&scm_resumes, ++resumes, relaxed);
			if ((resumes & 63) == 0) {
				IOSleep(1);     /* whatever interrupts it gets time to finish */
			}
			continue;
		}
		if ((int64_t)x0 == SCM_BUSY && busy++ < 20) {
			call = function;
			session = 0;
			IOSleep(30);
			continue;
		}
		result = (int64_t)x0;
		if (answer) {
			*answer = x1;
		}
		break;
	}
	os_atomic_store(&scm_open, 0, relaxed);
	began = now_ms() - began;
	lck_mtx_unlock(&scm_lock);
	if (resumes > 32 || busy || began > 500) {
		printf("zeta-scm: %#llx took %llu ms, interrupted %u times, busy %u times, result %lld\n", function, began, resumes, busy, result);
	}
	return result;
}

void
zeta_scm_report(void)
{
	const uint64_t function = os_atomic_load(&scm_open, relaxed), since = os_atomic_load(&scm_since, relaxed), now = now_ms();

	if (function && now > since + 2000) {
		printf("zeta-scm: %#llx is open for %llu ms, interrupted %u times\n", function, now - since,
		    os_atomic_load(&scm_resumes, relaxed));
	}
}
