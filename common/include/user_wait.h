#pragma once
#include "user_fd.h"
typedef struct {
    uint64_t space,key;
    unsigned bits;
} FutexWaiter;
int UserFutex(uint64_t root,const OsFutex *r);
void UserWakeTid(uint64_t root,uintptr_t address);
int UserPoll(uint64_t root,UserFd *files,uintptr_t array,size_t n,int timeout);
int UserSelectTimed(uint64_t root,UserFd *files,int n,const OsSelect *args,int ns);
int UserSelect(uint64_t root,UserFd *files,int n,const OsSelect *args);
