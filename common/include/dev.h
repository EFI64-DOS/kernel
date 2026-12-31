// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include "os_api.h"
#include <sys/stat.h>

// TTY minor numbers are one-based, including for inherited descriptors.
enum { DEV_NONE, DEV_NULL=32, DEV_ZERO, DEV_RANDOM, DEV_URANDOM,
       DEV_DIR, MNT_DIR, DEV_MISSING, DRI_DIR, DEV_FB, DEV_CARD, DEV_PTMX, PTS_DIR, DEV_PTS, DEV_FUSE };
int PtyLookup(const char *path,struct stat *st);
unsigned PtyList(char *out,unsigned capacity);
int DevLookup(const char *path);
int DevList(int node,char *out,unsigned capacity);
int DevStat(int node,struct stat *st);
int DevRandom(void *buf,size_t len);
int DevIoctl(uint64_t root,const OsFramebuffer *fb,int node,unsigned request,uintptr_t arg);
