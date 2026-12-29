#pragma once
#include "fs.h"

BOOLEAN IsoMount(BOOLEAN bootCd);
UINT32 IsoBlocks(void);
BOOLEAN IsoLabel(CHAR8 label[12]);
BOOLEAN IsoFind(const char *path, FsDirEntry *entry);
UINT32 IsoList(const FsDirEntry *dir, FsDirEntry *entries, UINT32 capacity);
UINT32 IsoRead(const FsDirEntry *entry, UINT32 offset, void *buffer, UINT32 length);
