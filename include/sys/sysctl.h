#ifndef FREESTANDING_SYS_SYSCTL_H
#define FREESTANDING_SYS_SYSCTL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int sysctl(const int *, unsigned int, void *, size_t *, const void *, size_t) {
    return -1;
}

static inline int sysctlbyname(const char *, void *, size_t *, const void *, size_t) {
    return -1;
}

#ifdef __cplusplus
}
#endif

#endif
