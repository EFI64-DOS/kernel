#pragma once
#include "user_fd.h"
typedef struct MappingFile MappingFile;
typedef struct {
    unsigned refs;
    uint64_t root;
    size_t bytes,heapSize;
    MappingFile *files;
} AddressSpace;
int MapFileSync(struct Description *file);
void MapWritten(struct Description *file,off_t offset,const void *data,size_t size);
intptr_t MapCreate(AddressSpace *, UserFd *,const OsMap *);
int MapChange(AddressSpace *,int,uintptr_t,size_t,int);
int MapCopy(AddressSpace *,AddressSpace *);
void MapRelease(AddressSpace *);
uintptr_t VmmFutexKey(uint64_t root,uintptr_t address);
