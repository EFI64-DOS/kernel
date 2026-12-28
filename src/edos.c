#include "heap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "edos.h"
#include "os_api.h"
#include "user.h"

int ExecEdosProgram(const uint8_t *raw, size_t size, char *const argv[], OsApi *api, const char *path) {
    const EdosExecHeader *h = (const EdosExecHeader *)raw;
    if (size < sizeof(*h) || h->magic != EDOS_MAGIC || h->version != EDOS_VERSION || !h->reserved ||
        h->reserved > h->file_size || (h->reserved & 4095) || !(h->flags & EDOS_FLAG_SPLIT) ||
        !(h->flags & EDOS_FLAG_OS_API) || !(h->flags & EDOS_FLAG_PIE) ||
        (h->flags &
         ~(EDOS_FLAG_DYNAMIC | EDOS_FLAG_SPLIT | EDOS_FLAG_PIE | EDOS_FLAG_NEEDS_FPU | EDOS_FLAG_CONSOLE | EDOS_FLAG_OS_API)) ||
        h->entry_offset >= h->file_size || h->file_size > h->mem_size || h->mem_size > EDOS_MAX_IMAGE ||
        h->file_size > size - sizeof(*h) || h->reloc_offset != sizeof(*h) + h->file_size ||
        size - h->reloc_offset < (uint64_t)h->reloc_count * 8 || h->stack_size > EDOS_MAX_STACK ||
        (h->stack_size && h->stack_size < 65536))
        return -2;

    size_t end=h->reloc_offset+(size_t)h->reloc_count*8;
    if (!!(h->flags&EDOS_FLAG_DYNAMIC) != (end<size)) return -2;
    size_t stackSize = h->stack_size ? h->stack_size : 256 * 1024;
    uint8_t *base = VmmAllocate(h->mem_size);
    if (!base)
        return -3;
    memcpy(base, raw + sizeof(*h), h->file_size);
    memset(base + h->file_size, 0, h->mem_size - h->file_size);
    uint64_t next = 0;
    for (uint32_t i = 0; i < h->reloc_count; ++i) {
        uint64_t site, value;
        memcpy(&site, raw + h->reloc_offset + (size_t)i * 8, 8);
        if (site < next || site > h->file_size || h->file_size - site < 8) {
            VmmFree(base);
            return -2;
        }
        next = site + 8;
        memcpy(&value, base + site, 8);
        value += USER_IMAGE - h->preferred_base;
        memcpy(base + site, &value, 8);
    }

    size_t pages = PAGE_ROUND(h->mem_size) / 4096;
    uint8_t *perm = HeapTryAlloc(pages);
    int rc = -3;
    if (perm) {
        memset(perm, 'W', pages);
        memset(perm, 'X', h->reserved / 4096);
        rc = UserRun(base, h->mem_size, perm, h->entry_offset, stackSize, raw+end, size-end, argv, api, path);
        return rc; // UserRun consumed the image and permissions.
    }
    VmmFree(base);
    return rc;
}
