// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>

enum { DEV_DRIVER=64 };
int DriverManage(int action,const char *path);
int DriverLookup(const char *name);
unsigned DriverList(char *out,unsigned count,unsigned capacity);
int DriverOpen(int node,int flags);
int DriverClose(int node);
intptr_t DriverIO(int node,int writing,void *buf,size_t len,size_t offset);
int DriverPoll(int node,int events);
long DriverIoctl(uint64_t root,int node,unsigned request,uintptr_t arg);
void *DriverMap(int node,size_t length,int prot,int64_t offset);
