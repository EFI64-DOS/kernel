#ifndef FREESTANDING_SYS_UTSNAME_H
#define FREESTANDING_SYS_UTSNAME_H

#include <asm/cpu.h>
#include <string.h>

struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

static inline int uname(struct utsname *buf) {
    if (!buf) return -1;
    strcpy(buf->sysname, "EFI64-DOS");
    strcpy(buf->nodename, "efi64dos");
    strcpy(buf->release, "1.0");
    strcpy(buf->version, "1.0");
    strcpy(buf->machine, ARCH_MACHINE);
    return 0;
}

#endif
