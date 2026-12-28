// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "os_api.h"

typedef struct {
    struct Description *file;
    int flags;
} UserFd;

int FdIsConsole(UserFd *table,int fd);
int FdInit(UserFd *table);
void FdCopy(UserFd *to, const UserFd *from);
void FdCloseAll(UserFd *table, int execOnly);
intptr_t FdCall(const OsApi *api, UserFd *table, uintptr_t op, uintptr_t a, uintptr_t b, uintptr_t c);
