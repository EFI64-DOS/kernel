// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include "os_api.h"
#include "unix_stream.h"

typedef struct {
    unsigned in,out,control,local;
    unsigned char line,cc[19];
} TerminalMode;
#define DEFAULT_TERMIOS {0x500,5,0xbf,0x8a3b,0,{3,28,127,21,4,0,1,0,17,19,26}}

typedef struct {
    struct Description *file;
    int flags;
} UserFd;

#ifdef EDOS_FUSE
struct stat;
int FuseBind(UserFd *,int,const char *,unsigned,unsigned);
int FuseClone(UserFd *,unsigned,unsigned);
int FuseServer(UserFd *,unsigned);
int FuseVector(UserFd *,unsigned,uint64_t,uintptr_t,size_t,int);
int FuseXattr(UserFd *,const OsXattr *,uint64_t);
int FusePath(const char *);
int FuseStat(const char *,struct stat *);
int FuseChange(const char *,unsigned,unsigned);
int FuseList(const char *,char *,unsigned);
int FuseControl(UserFd *,const char *,int,unsigned,unsigned);
#endif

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
enum { SOCKET_CREATE=100,SOCKET_BIND,SOCKET_LISTEN,SOCKET_CONNECT };
#include "inet.h"
void UserPtySignal(int group,int sig);
int FdPty(UserFd *,uintptr_t,unsigned,void *,int);
int FdLocalPair(UserFd *,int *,int,int);
int FdSocket(UserFd *table,unsigned fd,NetRequest *r,int flags);
int FdDirectory(UserFd *,char *,size_t,int,const char *);
int FdRelative(UserFd *,unsigned,const char *,char *);
int FdGetdents64(UserFd *,unsigned,void *,size_t);
int FdPread(UserFd *,unsigned,void *,size_t,off_t);
