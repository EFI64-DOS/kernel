#pragma once
#include "user_fd.h"
// Keep the contiguous break above mmap and below the main stack. Reserving
// virtual addresses here does not allocate frames or intermediate tables.
#define USER_HEAP_END (USER_END - (1ull<<30))
#define USER_HEAP_BASE (USER_HEAP_END - (64ull<<30))
typedef struct MappingFile MappingFile;
typedef struct {
    unsigned refs;
    uint64_t root;
    size_t bytes,heapSize,linuxBreak,imageSize;
    MappingFile *files;
    struct LinkMap *modules;
    int linking;
} AddressSpace;
size_t LinkSharedBytes(void);
int LinkStartup(AddressSpace *, void *image, size_t initialized, const void *table, size_t length);
intptr_t LinkOpen(AddressSpace *, const char *, unsigned);
intptr_t LinkSymbol(AddressSpace *, uintptr_t, const char *);
int LinkClose(AddressSpace *, uintptr_t);
int LinkCopy(AddressSpace *, AddressSpace *);
void LinkRelease(AddressSpace *);
int MapFileSync(struct Description *file);
void MapWritten(struct Description *file,off_t offset,const void *data,size_t size);
intptr_t MapCreate(AddressSpace *, UserFd *,const OsMap *,const OsFramebuffer *);
int MapChange(AddressSpace *,int,uintptr_t,size_t,int);
int MapCopy(AddressSpace *,AddressSpace *);
void MapRelease(AddressSpace *);
uintptr_t VmmFutexKey(uint64_t root,uintptr_t address);
