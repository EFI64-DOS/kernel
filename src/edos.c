#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "edos.h"
#include "os_api.h"
#include "font.h"
#include "keyboard.h"

typedef void (*Service)(void);
static const Service services[] = {
#define EDOS_SERVICE(name) (Service)&name,
#include "edos_services.def"
#undef EDOS_SERVICE
};

extern int EdosInvoke(int argc, char *const argv[], const void *table,
                      void *stackTop, void *entry);

int ExecEdosProgram(const uint8_t *raw, size_t size, char *const argv[], OsApi *api) {
    const EdosExecHeader *h = (const EdosExecHeader *)raw;
    if (size < sizeof(*h) || h->magic != EDOS_MAGIC || h->version != EDOS_VERSION ||
        h->reserved || !(h->flags & EDOS_FLAG_PIE) ||
        (h->flags & ~(EDOS_FLAG_PIE | EDOS_FLAG_NEEDS_FPU | EDOS_FLAG_CONSOLE | EDOS_FLAG_OS_API)) ||
        h->entry_offset >= h->file_size || h->file_size > h->mem_size ||
        h->mem_size > EDOS_MAX_IMAGE || h->file_size > size - sizeof(*h) ||
        h->reloc_offset != sizeof(*h) + h->file_size ||
        size - h->reloc_offset != (uint64_t)h->reloc_count * 8 ||
        h->stack_size > EDOS_MAX_STACK || (h->stack_size && h->stack_size < 65536))
        return -2;

    size_t stackSize = h->stack_size ? h->stack_size : 256 * 1024;
    uint8_t *allocation = malloc(h->mem_size + 4095 + stackSize);
    if (!allocation) return -3;
    uint8_t *base = (uint8_t *)(((uintptr_t)allocation + 4095) & ~(uintptr_t)4095);
    memcpy(base, raw + sizeof(*h), h->file_size);
    memset(base + h->file_size, 0, h->mem_size - h->file_size);
    uint64_t next = 0;
    for (uint32_t i = 0; i < h->reloc_count; ++i) {
        uint64_t site, value;
        memcpy(&site, raw + h->reloc_offset + (size_t)i * 8, 8);
        if (site < next || site > h->file_size || h->file_size - site < 8) {
            free(allocation);
            return -2;
        }
        next = site + 8;
        memcpy(&value, base + site, 8);
        value += (uintptr_t)base - h->preferred_base;
        memcpy(base + site, &value, 8);
    }

    int argc = 0;
    while (argv && argv[argc]) ++argc;
    KbdStream stream = {0};
    KbdStream *parent = KbdSwitchStream(&stream);
    const void *context = h->flags & EDOS_FLAG_OS_API ? (const void *)api : services;
    int rc = EdosInvoke(argc, argv, context, base + h->mem_size + stackSize,
                        base + h->entry_offset);
    ConsoleResetAnsi();
    KbdSwitchStream(parent);
    free(allocation);
    return rc;
}
