#pragma once
#include <sys/sendfile.h>
#define COPYFILE_DATA 8
static inline int fcopyfile(int from, int to, void *state, unsigned flags) {
    ssize_t n; (void)state; (void)flags;
    while ((n = sendfile(to, from, NULL, 1 << 20)) > 0) {}
    return n < 0 ? -1 : 0;
}
