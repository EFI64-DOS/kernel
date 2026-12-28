#include "heap.h"
#include "pmm.h"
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

// Software bits 9 and 10. Only managed RAM is copied on write.
#define PTE_COW (1ull<<9)
#define MANAGED (1ull<<10)

int VmmPrivate(uint64_t root,uint64_t va,const void *data,uint64_t flags) {
    uintptr_t pa=PmmFrame(data);
    if (!pa) return 0;
    if (!VmmMapPage(root,va,pa,flags)) {
        PmmRelease(pa);
        return 0;
    }
    *leaf(root,va,0)|=MANAGED;
    return 1;
}

static int cloneTable(uint64_t *src,uint64_t *dst,int level) {
    for (int i=0;i<512;i++) {
        uint64_t entry=src[i];
        if (!(entry&PRESENT)) continue;
        if (level>1) {
            uint64_t *child=VmmAllocate(4096);
            if (!child) return 0;
            dst[i]=(uintptr_t)child|PRESENT|VM_USER|VM_WRITE;
            if (!cloneTable((void *)(entry&ADDRESS),child,level-1)) return 0;
        } else {
            if (entry&MANAGED) {
                PmmRetain(entry&ADDRESS);
                if (entry&VM_WRITE) src[i]=entry=(entry&~VM_WRITE)|PTE_COW;
            }
            dst[i]=entry; // framebuffer intentionally remains shared
        }
    }
    return 1;
}

uint64_t VmmFork(uint64_t parent) {
    uint64_t root=VmmCloneKernelMappings();
    if (!root) return 0;
    unsigned index=USER_BASE>>39;
    uint64_t *child=VmmAllocate(4096);
    if (!child) { VmmDestroy(root); return 0; }
    ((uint64_t *)root)[index]=(uintptr_t)child|PRESENT|VM_USER|VM_WRITE;
    int ok=cloneTable((void *)(((uint64_t *)parent)[index]&ADDRESS),child,3);
    // Flush parent writes even on partial failure. A sole owner can
    // upgrade a leftover CoW entry without allocating.
    if (active()==parent) __asm__ volatile("mov %0,%%cr3"::"r"(parent):"memory");
    if (!ok) { VmmDestroy(root); return 0; }
    return root;
}

int VmmCow(uint64_t root,uint64_t va) {
    uint64_t *pte=leaf(root,va,0);
    const uint64_t required=PRESENT|VM_USER|MANAGED|PTE_COW;
    if (!pte || (*pte&required)!=required) return 0;
    uintptr_t old=*pte&ADDRESS;
    if (PmmRefs(old)>1) {
        uintptr_t pa=PmmFrame((void *)old);
        if (!pa) return -1;
        *pte=(*pte&~ADDRESS)|pa;
        PmmRelease(old);
    }
    *pte=(*pte&~PTE_COW)|VM_WRITE;
    flush(root,va);
    return 1;
}

int VmmUnmapPage(uint64_t root, uint64_t va) {
    uint64_t *pte = leaf(root, va, 0);
    if ((va & PAGE_MASK_4K) || !pte || !(*pte & PRESENT))
        return 0;
    if (*pte&MANAGED) PmmRelease(*pte&ADDRESS);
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
        // Kernel copyout must break sharing even if CR0.WP is clear.
        if (write && pte && (*pte&PTE_COW) && VmmCow(root,p)!=1) return 0;
        if (!pte || (*pte & need) != need)
            return 0;
    }
    return 1;
}

static void destroyTable(uint64_t entry, int level) {
    if (!(entry & PRESENT))
        return;
    uint64_t *table = (void *)(entry & ADDRESS);
    if (level > 1)
        for (int i = 0; i < 512; ++i)
            destroyTable(table[i], level - 1);
    else
        for (int i=0;i<512;i++)
            if (table[i]&MANAGED) PmmRelease(table[i]&ADDRESS);
    VmmFree(table);
}

void VmmDestroy(uint64_t root) {
    if (!root || root == kernel || root == active())
        return;
    destroyTable(((uint64_t *)root)[USER_BASE >> 39], 3);
    VmmFree((void *)root);
}
