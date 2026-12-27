#include "heap.h"
#include "vmm.h"
#include <stdlib.h>
#include <string.h>

#define PRESENT 1ull
#define LARGE 128ull
#define ADDRESS 0x000ffffffffff000ull
static uint64_t kernel;
static int nxEnabled;

static uint64_t active(void) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    return cr3 & ADDRESS;
}

void VmmInit(int nx) {
    uint64_t cr4;
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    if (!(cr4 & (1ull << 12)))
        kernel = active();
    nxEnabled = nx;
}

uint64_t VmmKernelRoot(void) { return kernel; }

void VmmSwitch(uint64_t root) {
    if (root && active() != root)
        __asm__ volatile("mov %0,%%cr3" ::"r"(root) : "memory");
}

// BootInfo supplies a contiguous identity-mapped heap. Never expose allocator
// headers or partial pages. Only free through the supervisor identity alias.
void *VmmAllocate(size_t size) {
    if (!size || size > SIZE_MAX - 8192)
        return NULL;
    size = PAGE_ROUND(size);
    void *raw = HeapTryAlloc(size + 4096 + sizeof(void *));
    if (!raw)
        return NULL;
    void **page = (void **)PAGE_ROUND((uintptr_t)raw + sizeof(void *));
    page[-1] = raw;
    return memset(page, 0, size);
}

void VmmFree(void *page) {
    if (page)
        free(((void **)page)[-1]);
}

uint64_t VmmCloneKernelMappings(void) {
    if (!kernel || (((uint64_t *)kernel)[USER_BASE >> 39] & PRESENT))
        return 0;
    uint64_t *root = VmmAllocate(4096);
    if (!root)
        return 0;
    for (int i = 0; i < 512; ++i)
        root[i] = ((uint64_t *)kernel)[i] & ~VM_USER;
    root[USER_BASE >> 39] = 0;
    return (uintptr_t)root;
}

static uint64_t *leaf(uint64_t root, uint64_t va, int create) {
    if (!root || root == kernel || va < USER_BASE || va >= USER_END)
        return NULL;
    uint64_t *table = (void *)root;
    for (int shift = 39; shift > 12; shift -= 9) {
        uint64_t *slot = &table[(va >> shift) & 511];
        if (!(*slot & PRESENT)) {
            if (!create)
                return NULL;
            void *child = VmmAllocate(4096);
            if (!child)
                return NULL;
            *slot = (uintptr_t)child | PRESENT | VM_WRITE | VM_USER;
        }
        if ((*slot & (LARGE | VM_USER | VM_WRITE)) != (VM_USER | VM_WRITE))
            return NULL;
        table = (void *)(*slot & ADDRESS);
    }
    return &table[(va >> 12) & 511];
}

static void flush(uint64_t root, uint64_t va) {
    if (root == active())
        __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

int VmmMapPage(uint64_t root, uint64_t va, uint64_t pa, uint64_t flags) {
    if ((va & PAGE_MASK_4K) || !pa || (pa & ~ADDRESS) || !(flags & VM_USER) ||
        (flags & ~(VM_USER | VM_WRITE | VM_NX)) || ((flags & VM_WRITE) && !(flags & VM_NX)))
        return 0;
    uint64_t *pte = leaf(root, va, 1);
    if (!pte || (*pte & PRESENT))
        return 0;
    *pte = pa | PRESENT | (nxEnabled ? flags : flags & ~VM_NX);
    flush(root, va);
    return 1;
}

int VmmUnmapPage(uint64_t root, uint64_t va) {
    uint64_t *pte = leaf(root, va, 0);
    if ((va & PAGE_MASK_4K) || !pte || !(*pte & PRESENT))
        return 0;
    *pte = 0;
    flush(root, va);
    return 1;
}

int VmmUserRange(uint64_t root, uint64_t va, size_t size, int write) {
    if (va < USER_BASE || va >= USER_END || size > USER_END - va)
        return 0;
    uint64_t need = PRESENT | VM_USER | (write ? VM_WRITE : 0);
    for (uint64_t p = va & ~PAGE_MASK_4K; p < va + size; p += 4096) {
        uint64_t *pte = leaf(root, p, 0);
        if (!pte || (*pte & need) != need)
            return 0;
    }
    return 1;
}

// Only tables belong to the tree. The process owns image, stack and heap
// allocations. Device pages such as the framebuffer must never be freed.
static void destroyTable(uint64_t entry, int level) {
    if (!(entry & PRESENT))
        return;
    uint64_t *table = (void *)(entry & ADDRESS);
    if (level > 1)
        for (int i = 0; i < 512; ++i)
            destroyTable(table[i], level - 1);
    VmmFree(table);
}

void VmmDestroy(uint64_t root) {
    if (!root || root == kernel || root == active())
        return;
    destroyTable(((uint64_t *)root)[USER_BASE >> 39], 3);
    VmmFree((void *)root);
}
