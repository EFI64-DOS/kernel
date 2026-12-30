// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "os_api.h"
#include "unix_stream.h"

typedef struct {
    struct Description *file;
    int flags;
} UserFd;

int FdRecordLock(UserFd *,unsigned,unsigned,OsRecordLock *,int);
void FdMoveLocks(UserFd *from,UserFd *to);
int FdInet(UserFd *,unsigned,OsInet *);
int FdDevice(UserFd *table,uintptr_t fd,int *mode);
int FdIsConsole(UserFd *table,int fd);
int FdUnixPair(UserFd *,const void *,size_t,UnixSink);
int FdInit(UserFd *table);
int FdNewConsole(UserFd *table);
void FdCopy(UserFd *to, const UserFd *from);
void FdCloseAll(UserFd *table, int execOnly);
intptr_t FdCall(const OsApi *api, UserFd *table, uintptr_t op, uintptr_t a, uintptr_t b, uintptr_t c);
short FdPoll(UserFd *table,int fd,short events);
int FdBacking(UserFd *table,int fd,UserFd *out);
void FdRelease(UserFd *fd);
void FdRetain(UserFd *fd);
int FdPage(UserFd *fd,void *page,off_t offset,int write);
