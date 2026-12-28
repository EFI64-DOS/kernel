// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <efi/efi.h>

// GPT on 512-byte logical sectors.
enum { GPT_COUNT = 128, GPT_TABLE_SECTORS = 32, GPT_TAIL = GPT_TABLE_SECTORS + 1 };
#define GPT_MAGIC 0x5452415020494645ULL
#pragma pack(push, 1)
typedef struct {
    UINT64 Signature;
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 HeaderCrc32;
    UINT32 Reserved;
    UINT64 CurrentLba;
    UINT64 BackupLba;
    UINT64 FirstUsableLba;
    UINT64 LastUsableLba;
    UINT8 DiskGuid[16];
    UINT64 PartitionEntriesLba;
    UINT32 NumPartitionEntries;
    UINT32 SizeOfPartitionEntry;
    UINT32 PartitionEntriesCrc32;
} GptHeader;

typedef struct {
    UINT8 TypeGuid[16];
    UINT8 UniqueGuid[16];
    UINT64 FirstLba;
    UINT64 LastLba;
    UINT64 Attributes;
    UINT16 Name[36];
} GptEntry;

#pragma pack(pop)
_Static_assert(sizeof(GptHeader) == 92, "GPT header size");
_Static_assert(sizeof(GptEntry) * GPT_COUNT == GPT_TABLE_SECTORS * 512, "GPT table size");

// On-disk EFI GUID byte order. EFS type 31534645-64ed-4f53-9a18-693850ed82b6.
static const UINT8 GptEspType[16] = {
    0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b
};
static const UINT8 GptEfsType[16] = {
    0x45,0x46,0x53,0x31,0xed,0x64,0x53,0x4f,0x9a,0x18,0x69,0x38,0x50,0xed,0x82,0xb6
};

// Standard EFI64-DOS GPT geometry. The installer requires matching copies.
int GptReadCopy(unsigned disk, UINT32 capacity, int backup, GptHeader *header, GptEntry *entries);
