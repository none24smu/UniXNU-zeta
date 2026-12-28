/* Calls to TrustZone (ZetaScm.c): one at a time, and continued until TrustZone has finished. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The SMC's x0 (0: done, negative: refused); *answer is its x1. */
int64_t zeta_scm_call(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer);
/* A line on the log when a call has been open for more than two seconds (the watchdog's thread asks). */
void zeta_scm_report(void);
#ifdef __cplusplus
}
#endif
