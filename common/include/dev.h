// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <sys/stat.h>

// TTY minor numbers are one-based, including for inherited descriptors.
enum { DEV_NONE, DEV_NULL=32, DEV_ZERO, DEV_RANDOM, DEV_URANDOM,
       DEV_DIR, MNT_DIR, DEV_MISSING };
int DevLookup(const char *path);
int DevList(int node,char *out,unsigned capacity);
int DevStat(int node,struct stat *st);
int DevRandom(void *buf,size_t len);
