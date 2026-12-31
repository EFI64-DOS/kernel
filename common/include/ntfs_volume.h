// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <efi/efi.h>
#include <stdint.h>
#include <stddef.h>

enum { DEV_NTFS=48, NTFS_SLOTS=16 };
static inline int NtfsNode(int node) { return node>=DEV_NTFS && node<DEV_NTFS+NTFS_SLOTS; }
UINT64 NtfsSize(unsigned i);
int NtfsClaim(unsigned i);
int NtfsFlush(unsigned i);
int NtfsRelease(unsigned i);
intptr_t NtfsTransfer(unsigned i,size_t *offset,void *buf,size_t len,int write);
