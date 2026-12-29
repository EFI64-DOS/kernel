#ifndef EFI64DOS_VMM_H
#define EFI64DOS_VMM_H
#include <stdint.h>
#include <stddef.h>
#define PAGE_SIZE_4K 4096ull
#define PAGE_MASK_4K (PAGE_SIZE_4K - 1)
#define PAGE_ROUND(n) (((n) + PAGE_MASK_4K) & ~PAGE_MASK_4K)
#define VM_WRITE 2ull
#define VM_USER 4ull
#define VM_NX (1ull << 63)
// Slot 128 is outside the firmware and legacy identity maps.
#define USER_BASE (128ull << 39)
#define USER_END (USER_BASE + (1ull << 39))
void VmmInit(int nx);
uint64_t VmmKernelRoot(void);
uint64_t VmmCloneKernelMappings(void);
int VmmMapPage(uint64_t root, uint64_t va, uint64_t pa, uint64_t flags);
int VmmUnmapPage(uint64_t root, uint64_t va);
int VmmUserRange(uint64_t root, uint64_t va, size_t size, int write);
int VmmMapLibrary(uint64_t root,uint64_t va,uintptr_t frame,int data);
int VmmPrivate(uint64_t root,uint64_t va,const void *data,uint64_t flags);
uint64_t VmmFork(uint64_t parent);
int VmmCow(uint64_t root,uint64_t va);
void VmmDestroy(uint64_t root);
int VmmIdentityRange(uint64_t base,size_t size);
void VmmSwitch(uint64_t root);
void *VmmAllocate(size_t size);
void VmmFree(void *ptr);
#endif
