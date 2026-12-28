// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "pmm.h"
#include "vmm.h"
#include <string.h>

// Carve frames from the identity heap in batches. The first page holds
// supervisor-only metadata. Empty batches return to the general allocator.
enum { BATCH=32, BUCKETS=256 };
typedef struct Batch {
    struct Batch *next, *available;
    unsigned used;
    uint32_t refs[BATCH];
    _Alignas(4096) unsigned char data[BATCH][4096];
} Batch;
static Batch *buckets[BUCKETS], *available;

static Batch **bucket(uintptr_t pa) {
    return &buckets[(pa>>17)%BUCKETS];
}

static Batch *owner(uintptr_t pa) {
    // A batch spans at most two 128 KiB address buckets. Index by the
    // first frame, checking the previous bucket for a straddling batch.
    for (unsigned i=0;i<2;i++)
        for (Batch *b=*bucket(pa-i*BATCH*4096);b;b=b->next)
            if (pa-(uintptr_t)b->data<sizeof b->data) return b;
    __builtin_trap();
}

uintptr_t PmmFrame(const void *source) {
    Batch *b=available;
    if (!b) {
        b=VmmAllocate(sizeof *b);
        if (!b) return 0;
        Batch **head=bucket((uintptr_t)b->data);
        b->next=*head;
        *head=available=b;
    }
    unsigned i=0;
    while (b->refs[i]) ++i;
    b->refs[i]=1;
    if (++b->used==BATCH) available=b->available;
    if (source) memcpy(b->data[i],source,4096);
    else memset(b->data[i],0,4096);
    return (uintptr_t)b->data[i];
}

static uint32_t *refs(Batch *b,uintptr_t pa) {
    return &b->refs[(pa-(uintptr_t)b->data)>>12];
}
unsigned PmmRefs(uintptr_t pa) { return *refs(owner(pa),pa); }
void PmmRetain(uintptr_t pa) { ++*refs(owner(pa),pa); }

void PmmRelease(uintptr_t pa) {
    Batch *b=owner(pa);
    if (--*refs(b,pa)) return;
    if (b->used--==BATCH) {
        b->available=available;
        available=b;
    }
    if (b->used) return;
    Batch **link=&available;
    while (*link!=b) link=&(*link)->available;
    *link=b->available;
    link=bucket((uintptr_t)b->data);
    while (*link!=b) link=&(*link)->next;
    *link=b->next;
    VmmFree(b);
}
