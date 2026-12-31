// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "os_api.h"

typedef enum { PERS_NATIVE, PERS_LINUX_ELF } ExecPersonality;
typedef struct {
    uintptr_t base,phdr;
    unsigned phnum;
    uintptr_t interpBase,interpEntry;
    uint8_t *interpImage,*interpPerms;
    size_t interpSize;
} ElfStart;

// Consumes the file buffer, also on validation failure.
int elf64_load(uint8_t *file,size_t length,char *const argv[],OsApi *api,const char *path);
int UserRunImage(void *image,size_t size,uint8_t *permissions,size_t entry,size_t stack,
                 const void *dynamic,size_t dynBytes,char *const argv[],OsApi *api,
                 const char *path,const ElfStart *elf);
