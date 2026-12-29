//
// Created by Jiamei on 2026/12/16.
//

#ifndef EFI64_DOS_HEAP_H
#define EFI64_DOS_HEAP_H
#include "bootinfo.h"
#include <stddef.h>

void *HeapTryAlloc(size_t size);
void *HeapTryRealloc(void *ptr, size_t size);

void HeapUsage(size_t *total,size_t *available);
void HeapInit(const BootInfo *Info);

#endif //EFI64_DOS_HEAP_H
