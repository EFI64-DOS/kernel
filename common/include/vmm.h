#ifndef EFI64DOS_VMM_H
#define EFI64DOS_VMM_H
#include <asm/page.h>
#include <stdint.h>
#include <stddef.h>
int VmmMaps(uint64_t root,char *buf,size_t cap);
void VmmInit(int nx);
uint64_t VmmKernelRoot(void);
uint64_t VmmCloneKernelMappings(void);
int VmmMapPage(uint64_t root, uint64_t va, uint64_t pa, uint64_t flags);
int VmmUnmapPage(uint64_t root, uint64_t va);
int VmmReadUser(uint64_t root,void *dest,uint64_t src,size_t size);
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
