/* In front of the small programs XNU builds for itself (SETUP/): what macOS has and Linux does not. */
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <byteswap.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#define __unused __attribute__((unused))
#define __dead2 __attribute__((noreturn))
#define __printflike(a, b) __attribute__((format(printf, a, b)))
#define getprogname() program_invocation_short_name
#define OSSwapInt32(x) bswap_32(x)
#define O_EXLOCK 0
#define O_SHLOCK 0
#define O_SYMLINK 0
#define EFTYPE EINVAL
#define KERN_SUCCESS 0
#define TRUE 1
#define FALSE 0
typedef int boolean_t, kern_return_t;
typedef uintptr_t vm_offset_t, vm_size_t, vm_address_t;
static inline void uuid_generate(unsigned char *out) {
    if (getrandom(out, 16, 0) != 16) abort();
    out[6] = (out[6] & 15) | 64; out[8] = (out[8] & 63) | 128;
}
/* The kernel's makefiles give installfile octal modes only. */
static inline void *setmode(const char *text) {
    char *end; const long mode = strtol(text, &end, 8); mode_t *set = *end ? NULL : (mode_t *)malloc(sizeof *set);
    if (set) *set = (mode_t)mode;
    return set;
}
static inline mode_t getmode(const void *set, mode_t old) {(void)old; return *(const mode_t *)set;}
