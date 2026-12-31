#include "proc.h"
#include "user.h"
#include <errno.h>
#include <strings.h>
#include "disk_controller.h"
#include "gpt.h"
#include <zlib.h>
#include "iso9660.h"
#include "fs.h"
#include "heap.h"
#include "efs.h"
#include "thread.h"
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <serial.h>
#include <time.h>

#pragma pack(push, 1)
typedef struct {
    UINT8 BootIndicator;
    UINT8 StartChs[3];
    UINT8 PartitionType;
    UINT8 EndChs[3];
    UINT32 StartLba;
    UINT32 SizeInSectors;
} MbrPartition;

typedef struct {
    UINT8 BootCode[446];
    MbrPartition Partitions[4];
    UINT16 Signature;
} MbrSector;

typedef struct {
    UINT8 JumpBoot[3];
    CHAR8 OemName[8];
    UINT16 BytesPerSector;
    UINT8 SectorsPerCluster;
    UINT16 ReservedSectors;
    UINT8 NumFats;
    UINT16 RootEntryCount;
    UINT16 TotalSectors16;
    UINT8 MediaType;
    UINT16 FatSize16;
    UINT16 SectorsPerTrack;
    UINT16 NumHeads;
    UINT32 HiddenSectors;
    UINT32 TotalSectors32;

    union {
        struct {
            UINT8 DriveNumber;
            UINT8 Reserved1;
            UINT8 BootSignature;
            UINT32 VolumeId;
            CHAR8 VolumeLabel[11];
            CHAR8 FsType[8];
        } fat16;

        struct {
            UINT32 FatSize32;
            UINT16 ExtFlags;
            UINT16 FsVersion;
            UINT32 RootCluster;
            UINT16 FsInfo;
            UINT16 BackupBootSector;
            UINT8 Reserved[12];
            UINT8 DriveNumber;
            UINT8 Reserved1;
            UINT8 BootSignature;
            UINT32 VolumeId;
            CHAR8 VolumeLabel[11];
            CHAR8 FsType[8];
        } fat32;
    } ext;
} FatBpb;

typedef struct {
    CHAR8 Name[11];
    UINT8 Attr;
    UINT8 NtRes;
    UINT8 CrtTimeTenth;
    UINT16 CrtTime;
    UINT16 CrtDate;
    UINT16 LstAccDate;
    UINT16 FirstClusterHi;
    UINT16 WrtTime;
    UINT16 WrtDate;
    UINT16 FirstClusterLo;
    UINT32 FileSize;
} FatDirItem;

// VFAT Long File Name (0x0F) 32-byte directory entry
typedef struct {
    UINT8 Order; // Sequence number (1..20), bit 6 (0x40) marks last LFN entry
    UINT16 Name1[5]; // 5 UTF-16LE characters
    UINT8 Attr; // Always 0x0F
    UINT8 Type; // 0x00 for name entries
    UINT8 Checksum; // Checksum of the 11-byte 8.3 short name
    UINT16 Name2[6]; // 6 UTF-16LE characters
    UINT16 FirstCluster; // Always 0x0000
    UINT16 Name3[2]; // 2 UTF-16LE characters
} FatLfnItem;
#pragma pack(pop)

#define FAT_ATTR_VOLUME_ID 0x08
#define FAT_ATTR_DIRECTORY 0x10
#define FAT_ATTR_LFN       0x0F

static FsBlockReadFn  gReadSectors  = NULL;
static FsBlockWriteFn gWriteSectors = NULL;
typedef struct VvfatReadOnly {
    struct VvfatReadOnly *next;
    UINT64 lba;
    UINT32 offset;
} VvfatReadOnly;

typedef struct {
    unsigned disk;
    BOOLEAN offline;
    Efs *efs;
    BOOLEAN installerDisk;
    BOOLEAN vvfat;
    VvfatReadOnly *readOnlyEntries;
    BOOLEAN store;
    UINT8 **pages;
    UINT32 rootEntries;
    UINT8 NumFats;
    UINT32 FatSize;
    UINT32 TotalClusters;
    FatType FatType;
    UINT64 PartStartLba;
    UINT32 VolumeSectors;
    UINT32 SectorsPerClust;
    UINT32 FatStartLba;
    UINT32 RootDirStartLba;
    UINT32 RootDirSectors;
    UINT32 DataStartLba;
    UINT32 RootCluster;
    UINT32 NextFreeCluster;
    UINT32 LastFreedDirectory;
} DiskVolume;

// File operations run cooperatively. The flush thread uses the disk stored
// on each queued write and never changes the foreground volume.
static DiskVolume volumes[24];
static unsigned volumeCount;
static DiskVolume *volume = volumes;

// A clean DOS 7 disk inside the shared FAT tree. Each fixed-length extent
// keeps vvfat's host allocation unchanged. Re-resolve extents on every boot.
enum { CD_DISK = 253, OSR_DISK = 254, PART_COUNT = 400, PART_SECTORS = 2048, BLOCK_SECTORS = 16 };
static UINT64 parts[PART_COUNT];
static UINT32 osrSectors;
static DiskVolume *osrVolume;
static BOOLEAN osrActive;

// DOS often writes the same FAT, directory and data block several times
// in succession. Coalesce these writes until eviction or a DOS session exit.
typedef struct {
    UINT32 key;
    UINT8 data[BLOCK_SECTORS * 512];
} OsrBlock;
static OsrBlock pending[256];

static UINT64 PartLba(UINT32 sector) {
    return parts[sector / PART_SECTORS] + sector % PART_SECTORS;
}

static BOOLEAN FlushBlock(OsrBlock *b) {
    if (!b->key) return TRUE;
    if (!DiskWriteSectors(volumes[0].disk, PartLba((b->key - 1) * BLOCK_SECTORS),
                          BLOCK_SECTORS, b->data)) return FALSE;
    b->key = 0;
    return TRUE;
}

static BOOLEAN TransferOsr(UINT64 sector, UINT32 count, UINT8 *data, BOOLEAN write) {
    if (!data || !count || sector >= osrSectors ||
        count > osrSectors - sector) return FALSE;
    while (count) {
        UINT32 index = sector / BLOCK_SECTORS;
        UINT32 offset = sector % BLOCK_SECTORS;
        UINT32 n = BLOCK_SECTORS - offset;
        if (n > count) n = count;
        OsrBlock *b = &pending[index % 256];
        if (write && osrActive) {
            if (b->key != index + 1) {
                if (!FlushBlock(b)) return FALSE;
                if (n < BLOCK_SECTORS && !DiskReadSectors(volumes[0].disk,
                        PartLba(sector - offset), BLOCK_SECTORS, b->data)) return FALSE;
                b->key = index + 1;
            }
            memcpy(b->data + offset * 512, data, n * 512);
        } else if (write) {
            if (!FlushBlock(b) || !DiskWriteSectors(volumes[0].disk, PartLba(sector), n, data))
                return FALSE;
        } else if (b->key == index + 1) {
            memcpy(data, b->data + offset * 512, n * 512);
        } else if (!DiskReadSectors(volumes[0].disk, PartLba(sector), n, data)) {
            return FALSE;
        }
        count -= n;
        sector += n;
        data += n * 512;
    }
    return TRUE;
}

static const UINT8 *bootMedia;
static UINT32 bootSectors;
static BOOLEAN ReadDisk(unsigned disk, UINT64 sector, UINT32 count, VOID *data) {
    if (disk == CD_DISK && bootMedia) {
        if (sector>=bootSectors || count>bootSectors-sector) return FALSE;
        memcpy(data,bootMedia+sector*512,count*512);
        return TRUE;
    }
    if (disk == CD_DISK) {
        UINT8 block[2048];
        if (sector + count > (UINT64)IsoBlocks()*4) return FALSE;
        while (count) {
            UINT32 off = sector % 4, n = 4-off;
            if (n > count) n = count;
            if (!DiskReadCdBlock(sector/4, block)) return FALSE;
            memcpy(data, block + off*512, n*512);
            data = (UINT8 *)data + n*512;
            sector += n;
            count -= n;
        }
        return TRUE;
    }
    if (disk == OSR_DISK) return TransferOsr(sector, count, data, FALSE);
    return DiskReadSectors(disk, sector, count, data);
}

static BOOLEAN WriteDisk(unsigned disk, UINT64 sector, UINT32 count, const VOID *data) {
    if (disk == OSR_DISK) return TransferOsr(sector, count, (UINT8 *)data, TRUE);
    return DiskWriteSectors(disk, sector, count, data);
}

// Keep the ISO drive at its boot-time letter when removable disks appear.
static unsigned isoIndex=24;
unsigned FsFatCount(void) { return isoIndex<24?isoIndex:volumeCount; }
unsigned FsDriveCount(void) {
    unsigned limit=volumeCount;
    if (isoIndex<24 && limit<=isoIndex) limit=isoIndex+1;
    return 2+limit;
}

BOOLEAN FsPresent(unsigned drive) {
    if (drive<2 || drive>=FsDriveCount()) return FALSE;
    return drive-2==isoIndex || !volumes[drive-2].offline;
}

BOOLEAN FsIsEfs(unsigned drive) {
    return drive >= 2 && drive < 2 + volumeCount && volumes[drive-2].efs != NULL;
}

int FsRootLink(const char *full, char target[16]) {
    unsigned drive = full[0]-'A';
    if (!FsIsEfs(drive) || (strcasecmp(full+2,"/lib") && strcasecmp(full+2,"/lib64") &&
                            strcasecmp(full+2,"/include"))) return 0;
    EfsInode n;
    if (efs_lstat(volumes[drive-2].efs,full+2,&n) || n.mode != EFS_SYMLINK ||
        n.size_bytes >= 16) return 0;
    memcpy(target,n.extents,n.size_bytes+1);
    return (int)n.size_bytes;
}

static BOOLEAN SelectVolume(unsigned drive) {
    if (drive < 2 || drive >= 2 + volumeCount || drive-2==isoIndex || volumes[drive-2].offline) return FALSE;
    volume = &volumes[drive - 2];
    return TRUE;
}

BOOLEAN FsSelectFat(unsigned drive) {
    return !FsIsEfs(drive) && SelectVolume(drive);
}

BOOLEAN FsGetGeometry(unsigned drive, FsGeometry *g) {
    if (!FsSelectFat(drive)) return FALSE;
    *g = (FsGeometry){volume->SectorsPerClust, volume->TotalClusters, volume->FatStartLba,
                      volume->NumFats, volume->FatSize, volume->rootEntries, volume->DataStartLba};
    return TRUE;
}

static UINT8 gSectorBuf[512];

// Bounded write-back queue. Writes are retained in insertion order so FAT
// and directory updates reach vvfat in the same order the filesystem issued
// them. Reads consult the newest queued copy for each sector.
#define FAT_WRITE_BUFFER_SECTORS 128
static UINT8 writeDisks[FAT_WRITE_BUFFER_SECTORS];
static UINT64 gWriteLbas[FAT_WRITE_BUFFER_SECTORS];
static UINT8 gWriteData[FAT_WRITE_BUFFER_SECTORS][512];
static UINT32 gWriteHead = 0;
static UINT32 gWriteCount = 0;
static volatile UINT32 gWriteLock;

static void LockWriteBuffer(void) {
    while (__atomic_exchange_n(&gWriteLock, 1, __ATOMIC_ACQUIRE))
        ThreadYield();
}

static void UnlockWriteBuffer(void) {
    __atomic_store_n(&gWriteLock, 0, __ATOMIC_RELEASE);
}

static BOOLEAN FlushBufferedSectors(UINT32 limit) {
    while (gWriteCount && limit) {
        // vvfat requires ordered single-sector writes.
        if (!WriteDisk(writeDisks[gWriteHead], gWriteLbas[gWriteHead], 1,
                              gWriteData[gWriteHead])) return FALSE;
        gWriteHead = (gWriteHead + 1) % FAT_WRITE_BUFFER_SECTORS;
        --gWriteCount;
        --limit;
    }
    return TRUE;
}

BOOLEAN FsFlushWrites(VOID) {
    LockWriteBuffer();
    BOOLEAN result = FlushBufferedSectors(gWriteCount);
    UnlockWriteBuffer();
    return result;
}

static INT32 FindBufferedSector(UINT64 lba) {
    for (UINT32 n = 0; n < gWriteCount; n++) {
        UINT32 idx = (gWriteHead + gWriteCount - 1 - n) % FAT_WRITE_BUFFER_SECTORS;
        if (writeDisks[idx] == volume->disk && gWriteLbas[idx] == lba) return (INT32)idx;
    }
    return -1;
}

static BOOLEAN WithinVolume(UINT64 lba, UINT32 count) {
    if (lba < volume->PartStartLba || count > volume->VolumeSectors) return FALSE;
    return lba - volume->PartStartLba <= volume->VolumeSectors - count;
}

static void InvalidateRange(UINT64 lba, UINT32 count) {
    DiskInvalidate(volume->disk,lba,count);
}

static BOOLEAN ReadSectorsCached(UINT64 lba, UINT32 count, VOID *buffer) {
    if (!buffer || !WithinVolume(lba, count)) return FALSE;
    LockWriteBuffer();
    UINT8 *out = (UINT8 *)buffer;
    UINT32 i = 0;
    while (i < count) {
        INT32 found = FindBufferedSector(lba + i);
        if (found >= 0) {
            memcpy(out + (size_t)i * 512, gWriteData[found], 512);
            i++;
        } else {
            UINT32 run = 1;
            while (i + run < count && FindBufferedSector(lba + i + run) < 0 && run < 255) run++;
            if (!ReadDisk(volume->disk, lba + i, run, out + (size_t)i * 512)) {
                UnlockWriteBuffer();
                return FALSE;
            }
            i += run;
        }
    }
    UnlockWriteBuffer();
    return TRUE;
}

// Windows issues whole-sector writes, including intermediate FAT states
// that QEMU's writable folder cannot commit. A prepared folder provides
// fixed files for changed sectors. Never change their physical FAT chains.
enum { SEGMENTS = 192, SLOTS = 127, PAGE_SECTORS = 16 };
typedef struct {
    UINT8 magic[8];
    UINT32 index, layout;
    UINT32 page[SLOTS];
    UINT8 reserved[500];
} ChangeHeader;
_Static_assert(sizeof(ChangeHeader) == 1024, "change header size");
static struct {
    UINT64 start[SEGMENTS];
    ChangeHeader header[SEGMENTS];
    UINT16 slot[65536];
    UINT32 used;
} changes;

static UINT64 ChangeLba(UINT32 slot) {
    return changes.start[slot / SLOTS] + (1 + slot % SLOTS) * PAGE_SECTORS;
}

static BOOLEAN ReadMountedSectors(UINT64 lba, UINT32 count, VOID *buffer) {
    if (!volume->store && !volume->pages) return ReadSectorsCached(lba, count, buffer);
    if (!buffer || !WithinVolume(lba, count)) return FALSE;
    UINT8 *out = buffer;
    UINT32 start = lba - volume->PartStartLba;
    while (count) {
        UINT32 off = start % PAGE_SECTORS;
        UINT32 n = PAGE_SECTORS - off;
        if (n > count) n = count;
        UINT32 page = start / PAGE_SECTORS;
        if (volume->pages && volume->pages[page]) {
            memcpy(out, volume->pages[page] + 512 * off, n * 512);
        } else {
            UINT16 slot = volume->store ? changes.slot[page] : 0;
            UINT64 physical = slot ? ChangeLba(slot - 1) + off : volume->PartStartLba + start;
            if (!ReadSectorsCached(physical, n, out)) return FALSE;
        }
        out += n * 512;
        start += n;
        count -= n;
    }
    return TRUE;
}

// Publish the page number only after its contents have reached the disk.
// Both slot numbers and page numbers use zero as the unallocated marker.
static BOOLEAN SaveChangePage(UINT32 page, UINT32 size, const UINT8 *data) {
    if (changes.used >= SEGMENTS * SLOTS) return FALSE;
    UINT32 slot = changes.used, segment = slot / SLOTS;
    UINT64 target = ChangeLba(slot);
    InvalidateRange(target, size);
    if (!WriteDisk(volume->disk, target, size, data)) return FALSE;
    ChangeHeader *h = &changes.header[segment];
    h->page[slot % SLOTS] = page + 1;
    InvalidateRange(changes.start[segment], 2);
    if (!WriteDisk(volume->disk, changes.start[segment], 2, h)) {
        h->page[slot % SLOTS] = 0;
        return FALSE;
    }
    changes.slot[page] = ++changes.used;
    return TRUE;
}

static BOOLEAN WriteMountedSectors(UINT64 lba, UINT32 count, const VOID *buffer) {
    const UINT8 *in = buffer;
    UINT32 start = lba - volume->PartStartLba;
    while (count) {
        UINT32 page = start / PAGE_SECTORS, off = start % PAGE_SECTORS;
        UINT32 n = PAGE_SECTORS - off;
        if (n > count) n = count;
        if (volume->pages && volume->pages[page]) {
            memcpy(volume->pages[page] + 512 * off, in, n * 512);
        } else if (volume->store && changes.slot[page]) {
            UINT64 target = ChangeLba(changes.slot[page] - 1) + off;
            InvalidateRange(target, n);
            if (!WriteDisk(volume->disk, target, n, in)) return FALSE;
        } else {
            UINT32 first = page * PAGE_SECTORS;
            UINT32 size = volume->VolumeSectors - first;
            if (size > PAGE_SECTORS) size = PAGE_SECTORS;
            static UINT8 data[PAGE_SECTORS * 512];
            if (n != size && !ReadSectorsCached(volume->PartStartLba + first, size, data)) return FALSE;
            memcpy(data + 512 * off, in, n * 512);
            if (volume->pages) {
                volume->pages[page] = HeapTryAlloc(size * 512);
                if (!volume->pages[page]) return FALSE;
                memcpy(volume->pages[page], data, size * 512);
            } else if (!SaveChangePage(page, size, data)) return FALSE;
        }
        start += n;
        count -= n;
        in += n * 512;
    }
    return TRUE;
}

static BOOLEAN WriteSectorsBuffered(UINT64 lba, UINT32 count, const VOID *buffer) {
    if (!buffer || !WithinVolume(lba, count)) return FALSE;
    if (volume->pages || volume->store) return WriteMountedSectors(lba, count, buffer);
    LockWriteBuffer();
    InvalidateRange(lba, count);
    const UINT8 *in = (const UINT8 *)buffer;
    for (UINT32 i = 0; i < count; i++) {
        // Allocation often edits the same sector hundreds of times,
        // alternating between FAT mirrors. Merge only consecutive FAT
        // edits on the dedicated image. Never cross a directory update.
        UINT64 fat = volume->PartStartLba + volume->FatStartLba;
        UINT64 end = fat + (UINT64)volume->NumFats * volume->FatSize;
        if (volume->installerDisk && lba + i >= fat && lba + i < end) {
            BOOLEAN merged = FALSE;
            for (UINT32 n = 0; n < gWriteCount; ++n) {
                UINT32 j = (gWriteHead + gWriteCount - 1 - n) % FAT_WRITE_BUFFER_SECTORS;
                if (writeDisks[j] != volume->disk || gWriteLbas[j] < fat || gWriteLbas[j] >= end) break;
                if ((gWriteLbas[j] - fat) % volume->FatSize != (lba + i - fat) % volume->FatSize) break;
                if (gWriteLbas[j] == lba + i) {
                    memcpy(gWriteData[j], in + (size_t)i * 512, 512);
                    merged = TRUE;
                    break;
                }
            }
            if (merged) continue;
        }
        if (gWriteCount == FAT_WRITE_BUFFER_SECTORS &&
            !FlushBufferedSectors(gWriteCount)) {
            UnlockWriteBuffer();
            return FALSE;
        }
        UINT32 idx = (gWriteHead + gWriteCount) % FAT_WRITE_BUFFER_SECTORS;
        writeDisks[idx] = volume->disk;
        gWriteLbas[idx] = lba + i;
        memcpy(gWriteData[idx], in + (size_t)i * 512, 512);
        gWriteCount++;
    }
    UnlockWriteBuffer();
    return TRUE;
}

void FsSerialPrintf(const char *format, ...) {
    CHAR8 text[256];
    va_list args;
    va_start(args, format);
    int length = vsnprintf((char *)text, sizeof(text), format, args);
    va_end(args);
    if (length < 0) return;
    KlogWrite((const char *)text);
    if ((size_t)length >= sizeof(text)) length = sizeof(text) - 1;
    for (int i = 0; i < length; i++) {
        if (text[i] == '\n') SerialPutChar('\r');
        SerialPutChar(text[i]);
    }
}

extern const char *GetCurrentWorkingDir(void);

// VFAT 8.3 short-name checksum (used to verify LFN entries belong to the following 8.3 entry)
static UINT8 ComputeLfnChecksum(const CHAR8 shortName[11]) {
    UINT8 sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = ((sum & 1) ? 0x80 : 0) + (sum >> 1) + (UINT8) shortName[i];
    }
    return sum;
}

typedef struct {
    CHAR8 Buffer[260];
    UINT8 Checksum;
    BOOLEAN Active;
} LfnState;

static void LfnReset(LfnState *st) {
    memset(st->Buffer, 0, sizeof(st->Buffer));
    st->Checksum = 0;
    st->Active = FALSE;
}

static void LfnConsumeEntry(LfnState *st, const FatLfnItem *lfn) {
    UINT8 order = lfn->Order & 0x1F;
    if (lfn->Order & 0x40) {
        // First LFN entry encountered on disk (which holds the END of the long name)
        LfnReset(st);
        st->Checksum = lfn->Checksum;
        st->Active = TRUE;
    } else if (!st->Active || lfn->Checksum != st->Checksum) {
        LfnReset(st);
        return;
    }

    if (order < 1 || order > 20) {
        LfnReset(st);
        return;
    }

    UINT32 baseIdx = (UINT32) (order - 1) * 13;
    UINT16 chars[13];
    for (int i = 0; i < 5; i++) chars[i] = lfn->Name1[i];
    for (int i = 0; i < 6; i++) chars[5 + i] = lfn->Name2[i];
    for (int i = 0; i < 2; i++) chars[11 + i] = lfn->Name3[i];

    for (int i = 0; i < 13; i++) {
        UINT32 pos = baseIdx + i;
        if (pos >= 255) break;
        UINT16 uc = chars[i];
        if (uc == 0x0000 || uc == 0xFFFF) {
            st->Buffer[pos] = '\0';
            break;
        }
        // Convert UTF-16LE to ASCII/CP437 fallback
        st->Buffer[pos] = (uc < 0x80) ? (CHAR8) uc : '?';
    }
    st->Buffer[255] = '\0';
}

static BOOLEAN IsValidFatBpb(const FatBpb *bpb) {
    if (bpb->BytesPerSector != 512) return FALSE;
    if (bpb->SectorsPerCluster == 0 || (bpb->SectorsPerCluster & (bpb->SectorsPerCluster - 1)) != 0) return FALSE;
    if (bpb->ReservedSectors == 0 || bpb->NumFats == 0) return FALSE;
    UINT32 fatSz = (bpb->FatSize16 != 0) ? bpb->FatSize16 : bpb->ext.fat32.FatSize32;
    UINT32 totSec = (bpb->TotalSectors16 != 0) ? bpb->TotalSectors16 : bpb->TotalSectors32;
    return (fatSz > 0 && totSec > 0);
}

static BOOLEAN IsEoc(UINT32 cluster) {
    switch (volume->FatType) {
        case FAT_TYPE_FAT12: return cluster >= 0x0FF8;
        case FAT_TYPE_FAT16: return cluster >= 0xFFF8;
        case FAT_TYPE_FAT32: return cluster >= 0x0FFFFFF8;
        default: return TRUE;
    }
}

static UINT32 ClusterToLba(UINT32 cluster) {
    return volume->DataStartLba + (cluster - 2) * volume->SectorsPerClust;
}

static UINT32 ReadNextCluster(UINT32 cluster) {
    if (volume->FatType == FAT_TYPE_FAT12) {
        UINT32 fatOffset = cluster + (cluster / 2);
        UINT32 fatSector = volume->FatStartLba + (fatOffset / 512);
        UINT32 entOffset = fatOffset % 512;

        UINT8 twoSectors[1024];
        if (!gReadSectors(volume->PartStartLba + fatSector, 1, twoSectors)) return 0x0FFF;
        if (entOffset == 511) {
            if (!gReadSectors(volume->PartStartLba + fatSector + 1, 1, twoSectors + 512)) return 0x0FFF;
        }
        UINT16 val = *(UINT16 *) (twoSectors + entOffset);
        return (cluster & 1) ? (val >> 4) : (val & 0x0FFF);
    }

    if (volume->FatType == FAT_TYPE_FAT16) {
        UINT32 fatOffset = cluster * 2;
        UINT32 fatSector = volume->FatStartLba + (fatOffset / 512);
        UINT32 entOffset = fatOffset % 512;
        if (!gReadSectors(volume->PartStartLba + fatSector, 1, gSectorBuf)) return 0xFFFF;
        return *(UINT16 *) (gSectorBuf + entOffset);
    }

    if (volume->FatType == FAT_TYPE_FAT32) {
        UINT32 fatOffset = cluster * 4;
        UINT32 fatSector = volume->FatStartLba + (fatOffset / 512);
        UINT32 entOffset = fatOffset % 512;
        if (!gReadSectors(volume->PartStartLba + fatSector, 1, gSectorBuf)) return 0x0FFFFFFF;
        return *(UINT32 *) (gSectorBuf + entOffset) & 0x0FFFFFFF;
    }

    return 0x0FFFFFFF;
}

static void Format83Name(const CHAR8 raw[11], CHAR8 out[13]) {
    UINT32 pos = 0;
    INT32 baseEnd = 7;
    while (baseEnd >= 0 && raw[baseEnd] == ' ') baseEnd--;
    for (INT32 i = 0; i <= baseEnd; i++) out[pos++] = raw[i];

    INT32 extEnd = 10;
    while (extEnd >= 8 && raw[extEnd] == ' ') extEnd--;
    if (extEnd >= 8) {
        out[pos++] = '.';
        for (INT32 i = 8; i <= extEnd; i++) out[pos++] = raw[i];
    }
    out[pos] = '\0';
}

static BOOLEAN NameEqualsIgnoreCase(const CHAR8 *a, const CHAR8 *b) {
    while (*a && *b) {
        if (toupper((unsigned char) *a) != toupper((unsigned char) *b)) return FALSE;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int EfsDiskRead(void *ctx, uint64_t block, void *data) {
    DiskVolume *v = ctx;
    return block >= v->VolumeSectors / 8 ||
           !ReadDisk(v->disk, v->PartStartLba + block * 8, 8, data);
}

static int flush_efs(void *ctx) { return !DiskFlush(((DiskVolume *)ctx)->disk); }

static int EfsDiskWrite(void *ctx, uint64_t block, const void *data) {
    DiskVolume *v = ctx;
    return block >= v->VolumeSectors / 8 ||
           !WriteDisk(v->disk, v->PartStartLba + block * 8, 8, data);
}

static uint64_t EfsTime(void *ctx) {
    (void)ctx;
    time_t t = time(NULL);
    return t < 0 ? 0 : (uint64_t)t;
}

// Private EFS instance with no disk device or cache writeback. Keep /tmp
// in its namespace so open descriptors retain their canonical DOS paths.
#ifndef EDOS_TMP_MIB
#define EDOS_TMP_MIB 16
#endif
enum { TMP_BLOCKS = EDOS_TMP_MIB * 256, TMP_INODES = 512 };
static Efs *tmpfs;
_Static_assert(TMP_BLOCKS <= EFS_BLOCK_SIZE * 8 && TMP_BLOCKS % 8 == 0, "tmpfs requires one bitmap block");
static unsigned char *tmpPages[TMP_BLOCKS];

static int TmpRead(void *ctx, uint64_t block, void *data) {
    (void)ctx;
    if (block >= TMP_BLOCKS) return -1;
    if (tmpPages[block]) memcpy(data, tmpPages[block], EFS_BLOCK_SIZE);
    else memset(data, 0, EFS_BLOCK_SIZE);
    return 0;
}

static int TmpWrite(void *ctx, uint64_t block, const void *data) {
    (void)ctx;
    if (block >= TMP_BLOCKS) return -1;
    unsigned char *page = tmpPages[block];
    if (!page) {
        page = HeapTryAlloc(EFS_BLOCK_SIZE);
        if (!page) return -1;
        tmpPages[block] = page;
    } else if (tmpfs && block == efs_info(tmpfs)->bitmap_start_blk) {
        // One bitmap block covers the whole mount. Return released blocks
        // to the heap on unlink and truncate, including indirect extents.
        const unsigned char *bits = data;
        for (unsigned i = 0; i < TMP_BLOCKS / 8; ++i) {
            unsigned released = page[i] & ~bits[i];
            while (released) {
                unsigned b = i * 8 + __builtin_ctz(released);
                free(tmpPages[b]);
                tmpPages[b] = NULL;
                released &= released - 1;
            }
        }
    }
    memcpy(page, data, EFS_BLOCK_SIZE);
    return 0;
}

static BOOLEAN MountTmp(void) {
    if (tmpfs) return TRUE;
    EfsDevice dev = {NULL, TMP_BLOCKS, TmpRead, TmpWrite, EfsTime, NULL};
    if (efs_format(&dev, TMP_INODES) || efs_mount(&tmpfs, &dev) ||
        efs_create_as(tmpfs, "/tmp", EFS_DIR, 0, 0, 0777)) {
        efs_unmount(tmpfs);
        tmpfs = NULL;
        for (unsigned i = 0; i < TMP_BLOCKS; ++i) {
            free(tmpPages[i]);
            tmpPages[i] = NULL;
        }
        return FALSE;
    }
    efs_dos_lookup(tmpfs);
    FsSerialPrintf("tmpfs mounted on C:/tmp (%u KiB limit)\n", TMP_BLOCKS * 4);
    return TRUE;
}

BOOLEAN FsTmpPath(unsigned drive, const char *path) {
    return drive == 2 && !strncasecmp(path, "/tmp", 4) && (!path[4] || path[4] == '/');
}

// Caller selects the volume first. Paths have already been normalized.
static Efs *PathFs(const char *path) {
    return FsTmpPath(2 + (volume - volumes), path) ? tmpfs : volume->efs;
}

#ifdef EDOS_NTFS
#include "ntfs.inc"
#endif
static int MountVolume(unsigned disk, UINT64 foundLba, UINT64 limit) {
    if (!limit) return 0;
    unsigned index=volumeCount?1:0; // Never assign a replacement disk to C:.
    while (index<24 && (index==isoIndex || (index<volumeCount && !volumes[index].offline))) index++;
    if (index>=24) return 0;
    for (unsigned i = 0; i < volumeCount; ++i)
        if (!volumes[i].offline && volumes[i].disk == disk && volumes[i].PartStartLba == foundLba) return 0;
    volume = &volumes[index];
    memset(volume, 0, sizeof(*volume));
    volume->offline=TRUE;
    volume->disk = disk;
    if (!ReadDisk(disk, foundLba, 1, gSectorBuf)) return 0;
#ifdef EDOS_NTFS
    if (ntfsProbe(disk,foundLba,limit,gSectorBuf)) return 0;
#endif
    uint64_t magic;
    memcpy(&magic, gSectorBuf, sizeof magic);
    if (magic == EFS_MAGIC) {
        uint64_t blocks;
        memcpy(&blocks, gSectorBuf + 8, sizeof blocks);
        if (!blocks || blocks > UINT32_MAX / 8 || blocks * 8 > limit ||
            foundLba + blocks * 8 < foundLba) return 0;
        volume->PartStartLba = foundLba;
        volume->VolumeSectors = blocks * 8;
        EfsDevice dev = {volume, blocks, EfsDiskRead, disk == CD_DISK ? NULL : EfsDiskWrite, EfsTime, flush_efs};
        int rc = efs_mount(&volume->efs, &dev);
        if (rc) {
            FsSerialPrintf("EFS mount failed: %s\n", efs_error(rc));
            return 0;
        }
        FsSerialPrintf("EFS journal: %s\n", efs_journal_status(volume->efs) == 2 ?
                       "replayed" : efs_journal_status(volume->efs) ? "clean" : "legacy");
        efs_dos_lookup(volume->efs);
        volume->SectorsPerClust = 8;
        volume->TotalClusters = blocks - efs_info(volume->efs)->data_start_blk;
        FsSerialPrintf("EFS mount: %c: start=%llu blocks=%u\n", 'C'+index,
                       (unsigned long long)foundLba, (unsigned)blocks);
        volume->offline=FALSE;
        if (index>=volumeCount) volumeCount=index+1;
        return 1;
    }
    FatBpb *bpb = (FatBpb *)gSectorBuf;
    if (!IsValidFatBpb(bpb)) return 0;
    UINT32 rootDirSectors = ((bpb->RootEntryCount * 32) + 511) / 512;
    UINT32 fatSize = (bpb->FatSize16 != 0) ? bpb->FatSize16 : bpb->ext.fat32.FatSize32;
    UINT32 totalSectors = (bpb->TotalSectors16 != 0) ? bpb->TotalSectors16 : bpb->TotalSectors32;
    UINT64 dataStart = bpb->ReservedSectors + (UINT64)bpb->NumFats * fatSize + rootDirSectors;
    if (totalSectors > limit || dataStart >= totalSectors || foundLba + totalSectors < foundLba) return 0;
    volume->rootEntries = bpb->RootEntryCount;
    UINT32 dataSectors = totalSectors - dataStart;
    UINT32 totalClusters = dataSectors / bpb->SectorsPerCluster;
    if (!totalClusters || totalClusters > 0x0ffffff5) return 0;
    if (totalClusters < 4085) {
        volume->FatType = FAT_TYPE_FAT12;
    } else if (totalClusters < 65525) {
        volume->FatType = FAT_TYPE_FAT16;
    } else {
        volume->FatType = FAT_TYPE_FAT32;
    }
    unsigned bits = volume->FatType == FAT_TYPE_FAT12 ? 12 : volume->FatType == FAT_TYPE_FAT16 ? 16 : 32;
    if ((UINT64)(totalClusters + 2) * bits > (UINT64)fatSize * 4096) return 0;
    if (bits == 32 && (bpb->ext.fat32.RootCluster < 2 ||
                       bpb->ext.fat32.RootCluster >= totalClusters + 2)) return 0;
    volume->PartStartLba = foundLba;
    volume->VolumeSectors = totalSectors;
    volume->SectorsPerClust = bpb->SectorsPerCluster;
    volume->FatStartLba = bpb->ReservedSectors;
    volume->RootDirStartLba = bpb->ReservedSectors + (bpb->NumFats * fatSize);
    volume->RootDirSectors = rootDirSectors;
    volume->DataStartLba = dataStart;
    volume->RootCluster = (volume->FatType == FAT_TYPE_FAT32) ? bpb->ext.fat32.RootCluster : 0;
    volume->NumFats       = bpb->NumFats;
    volume->FatSize       = fatSize;
    volume->TotalClusters = totalClusters;
    volume->NextFreeCluster = 2;
    volume->LastFreedDirectory = 0;
    FsSerialPrintf("FAT mount: type=%u start=%llu sectors/cluster=%u clusters=%u\n",
                   (unsigned)volume->FatType, (unsigned long long)volume->PartStartLba,
                   volume->SectorsPerClust, volume->TotalClusters);
    volume->offline=FALSE;
    if (index>=volumeCount) volumeCount=index+1;
    return 1;
}

static BOOLEAN Extended(UINT8 type) {
    return type == 5 || type == 0x0f || type == 0x85;
}

int FsFatPartition(unsigned disk, UINT32 start, UINT32 sectors) {
    for (unsigned i=0;i<volumeCount;i++) {
        DiskVolume *v=volumes+i;
        if (v->disk==disk && v->PartStartLba==start && v->VolumeSectors<=sectors &&
            (v->FatType==FAT_TYPE_FAT16 || v->FatType==FAT_TYPE_FAT32)) return i+2;
    }
    return -1;
}

static void ScanDisk(unsigned disk) {
    MbrSector mbr;
    if (!ReadDisk(disk, 0, 1, &mbr)) return;
#ifdef EDOS_NTFS
    if (ntfsProbe(disk,0,~0ULL,(const UINT8 *)&mbr)) return;
#endif
    if (!memcmp(&mbr, "EFS1", 4) || IsValidFatBpb((FatBpb *)&mbr)) {
        if (MountVolume(disk,0,~0ULL)) return;
    }
    if (mbr.Signature != 0xaa55) return;
    if (mbr.Partitions[0].PartitionType == 0xee) {
        UINT8 sector[512];
        if (!ReadDisk(disk, 1, 1, sector)) return;
        GptHeader header = *(GptHeader *)sector;
        UINT32 size = header.SizeOfPartitionEntry;
        if (header.Signature != GPT_MAGIC || size < sizeof(GptEntry) ||
            size > 512 || 512 % size) return;
        for (unsigned i = 0; i < header.NumPartitionEntries && i < 4096; ++i) {
            unsigned off = i * size;
            if (!(off % 512) && !ReadDisk(disk, header.PartitionEntriesLba + off/512, 1, sector)) break;
            GptEntry *e = (GptEntry *)(sector + off % 512);
            static const UINT8 unused[16];
            if (memcmp(e->TypeGuid, unused, 16) && e->FirstLba && e->LastLba >= e->FirstLba)
                MountVolume(disk, e->FirstLba, e->LastLba - e->FirstLba + 1);
        }
        return;
    }
    for (unsigned i = 0; i < 4; ++i) {
        MbrPartition p = mbr.Partitions[i];
        if (!p.PartitionType || !p.StartLba) continue;
        if (!Extended(p.PartitionType)) {
            if (MountVolume(disk, p.StartLba, p.SizeInSectors)) {
                volume->installerDisk = !memcmp(mbr.BootCode + 440, "EF95", 4);
                // MountVolume left the partition boot sector in gSectorBuf.
                const FatBpb *bpb = (const FatBpb *)gSectorBuf;
                volume->vvfat = volume->FatType == FAT_TYPE_FAT16 &&
                    !memcmp(mbr.BootCode + 440, "\xfa\xfd\x1a\xbe", 4) &&
                    bpb->ext.fat16.VolumeId == 0xfabe1afd &&
                    !memcmp(bpb->OemName, "MSWIN4.1", 8);
            }
            continue;
        }
        UINT64 base = p.StartLba, next = base;
        for (unsigned n = 0; n < 128; ++n) {
            MbrSector ebr;
            if (!ReadDisk(disk, next, 1, &ebr) || ebr.Signature != 0xaa55) break;
            MbrPartition logical = ebr.Partitions[0], link = ebr.Partitions[1];
            if (logical.PartitionType && logical.StartLba)
                MountVolume(disk, next + logical.StartLba, logical.SizeInSectors);
            if (!Extended(link.PartitionType) || !link.StartLba) break;
            next = base + link.StartLba;
        }
    }
}

static BOOLEAN MountChangeStore(void) {
    FsDirEntry entry;
    if (!volume->vvfat || !FsFindPath((const CHAR8 *)"C:/EFI95/B000.DAT", &entry)) return TRUE;
    if (volume->SectorsPerClust != PAGE_SECTORS || volume->VolumeSectors > 65536 * PAGE_SECTORS)
        return FALSE;
    memset(&changes, 0, sizeof changes);
    // Check the base allocation layout before reusing sector numbers.
    UINT32 layout = 2166136261u;
    for (UINT32 i = 0; i < volume->FatSize; ++i) {
        if (!FsReadVolumeSectors(volume->FatStartLba + i, 1, gSectorBuf)) return FALSE;
        for (unsigned j = 0; j < 512; ++j) layout = (layout ^ gSectorBuf[j]) * 16777619u;
    }
    for (unsigned i = 0; i < SEGMENTS; ++i) {
        char path[40];
        snprintf(path, sizeof path, "C:/EFI95/B%03u.DAT", i);
        if (!FsFindPath((const CHAR8 *)path, &entry) || entry.IsDirectory ||
            entry.FileSize != 1024 * 1024 || entry.FirstCluster < 2 ||
            entry.FirstCluster + 128 > volume->TotalClusters + 2) return FALSE;
        for (UINT32 c = entry.FirstCluster; c < entry.FirstCluster + 127; ++c)
            if (ReadNextCluster(c) != c + 1) return FALSE;
        UINT64 start = volume->PartStartLba + ClusterToLba(entry.FirstCluster);
        changes.start[i] = start;
        ChangeHeader *h = &changes.header[i];
        if (!ReadDisk(volume->disk, start, 2, h) ||
            memcmp(h->magic, "EFI95V01", 8) || h->index != i ||
            (h->layout && h->layout != layout)) return FALSE;
        h->layout = layout;
        for (unsigned j = 0; j < SLOTS; ++j) {
            if (!h->page[j]) continue;
            UINT32 page = h->page[j] - 1;
            if (page >= (volume->VolumeSectors + PAGE_SECTORS - 1) / PAGE_SECTORS || changes.slot[page] ||
                changes.used != i * SLOTS + j) return FALSE;
            changes.slot[page] = ++changes.used;
        }
    }
    volume->store = TRUE;
    FsSerialPrintf("Windows change store: %u pages, layout %08x\n", changes.used, layout);
    return TRUE;
}

static void MountOsr(void) {
    if (!volumeCount || volumeCount == 24 || !volume->vvfat || volume->store ||
        volume->SectorsPerClust != BLOCK_SECTORS) return;
    osrSectors = PART_COUNT * PART_SECTORS;
    for (unsigned i = 0; i < osrSectors / PART_SECTORS; ++i) {
        char name[32];
        FsDirEntry file;
        snprintf(name, sizeof name, "C:/OSR2/V%03u.DAT", i);
        if (!FsFindPath((const CHAR8 *)name, &file) || file.IsDirectory ||
            file.FileSize != PART_SECTORS * 512 || file.FirstCluster < 2 ||
            file.FirstCluster + PART_SECTORS / BLOCK_SECTORS > volume->TotalClusters + 2) return;
        UINT32 last = file.FirstCluster + PART_SECTORS / BLOCK_SECTORS - 1;
        for (UINT32 c = file.FirstCluster; c < last; ++c)
            if (ReadNextCluster(c) != c + 1) return;
        if (!IsEoc(ReadNextCluster(last))) return;
        parts[i] = volume->PartStartLba + ClusterToLba(file.FirstCluster);
        if (!i) {
            MbrSector mbr;
            if (!ReadDisk(OSR_DISK, 0, 1, &mbr) || mbr.Signature != 0xaa55 ||
                memcmp(mbr.BootCode + 440, "EF95", 4) || mbr.Partitions[0].StartLba != 63) return;
            osrSectors = mbr.Partitions[0].SizeInSectors + 63;
            if (osrSectors != PART_COUNT * PART_SECTORS && osrSectors != 360 * PART_SECTORS) return;
        }
    }
    unsigned before = volumeCount;
    MountVolume(OSR_DISK, 63, osrSectors - 63);
    if (before < volumeCount) {
        osrVolume = volume;
        osrVolume->installerDisk = TRUE;
        FsSerialPrintf("OSR2 volume mounted on %c:\n", 'C' + before);
    }
    volume = volumes;
}

unsigned FsOsrDrive(void) {
    return osrVolume ? 2 + (osrVolume - volumes) : 0;
}

BOOLEAN FsFinishWindows(void) {
    if (!osrActive) return TRUE;
    osrActive = FALSE;
    BOOLEAN ok = TRUE;
    for (unsigned i = 0; i < 256; ++i)
        if (!FlushBlock(&pending[i])) ok = FALSE;
    return ok;
}

static int systemDisk = -2;
static UINT32 systemEsp, espLength;

struct Efs *FsSystemEfs(void) { return systemDisk >= 0 && volumeCount ? volumes[0].efs : NULL; }
int FsSystemDisk(void) { return systemDisk; }

BOOLEAN FsReadEsp(UINT32 sector, UINT32 count, VOID *buffer) {
    if (systemDisk == -2 || !count || sector >= espLength || count > espLength-sector) return FALSE;
    return ReadDisk(systemDisk == -1 ? CD_DISK : (unsigned)systemDisk,
                    (UINT64)systemEsp + sector, count, buffer);
}

// The installer writes a contiguous ESP/EFS pair. Verify the complete
// table before using either copy to identify the installation source.
int GptReadCopy(unsigned disk, UINT32 capacity, int backup, GptHeader *header, GptEntry *entries) {
    if (capacity <= 2*GPT_TAIL+1) return 0;
    UINT8 sector[512];
    UINT32 lba = backup ? capacity-1 : 1;
    if (!ReadDisk(disk, lba, 1, sector)) return 0;
    GptHeader h;
    memcpy(&h, sector, sizeof h);
    *header = h;
    UINT32 expected = h.HeaderCrc32;
    h.HeaderCrc32 = 0;
    return h.Signature == GPT_MAGIC && h.Revision == 0x10000 && h.HeaderSize == sizeof h &&
        h.CurrentLba == lba && h.BackupLba == (backup ? 1 : capacity-1) &&
        h.PartitionEntriesLba == (backup ? capacity-GPT_TAIL : 2) &&
        h.NumPartitionEntries == GPT_COUNT && h.SizeOfPartitionEntry == sizeof(GptEntry) &&
        h.FirstUsableLba >= 2+GPT_TABLE_SECTORS && h.LastUsableLba < capacity-GPT_TAIL &&
        h.FirstUsableLba <= h.LastUsableLba && !h.Reserved &&
        crc32(0, (const Bytef *)&h, sizeof h) == expected &&
        ReadDisk(disk, h.PartitionEntriesLba, GPT_TABLE_SECTORS, entries) &&
        crc32(0, (const Bytef *)entries, GPT_TABLE_SECTORS*512) == h.PartitionEntriesCrc32;
}

static int bootPair(unsigned disk, UINT32 id, UINT32 *start, UINT32 *sectors,
                    UINT32 *esp, UINT32 *length) {
    static GptEntry entries[GPT_COUNT];
    GptHeader h;
    UINT32 capacity;
    char model[41], serial[21];
    if (!DiskIdentify(disk, &capacity, model, serial) || capacity <= 2*GPT_TAIL+1 ||
        (!GptReadCopy(disk,capacity,0,&h,entries) && !GptReadCopy(disk,capacity,1,&h,entries)))
        return 0;
    for (unsigned i=0; i<GPT_COUNT; ++i) {
        GptEntry *e = entries+i;
        if (memcmp(e->TypeGuid,GptEfsType,16) || e->FirstLba > e->LastLba ||
            e->LastLba > h.LastUsableLba || e->FirstLba < h.FirstUsableLba ||
            !ReadDisk(disk,e->FirstLba,1,gSectorBuf) || memcmp(gSectorBuf,"EFS1",4) ||
            (id && memcmp(gSectorBuf+64,&id,4))) continue;
        for (unsigned j=0; j<GPT_COUNT; ++j) {
            GptEntry *a = entries+j;
            if (memcmp(a->TypeGuid,GptEspType,16) || a->FirstLba < h.FirstUsableLba ||
                a->FirstLba > a->LastLba || a->LastLba != e->FirstLba-1) continue;
            *start = e->FirstLba;
            *sectors = e->LastLba-e->FirstLba+1;
            *esp = a->FirstLba;
            *length = a->LastLba-a->FirstLba+1;
            return 1;
        }
    }
    return 0;
}

// Mount the boot EFS first. Its device context points into volumes[], so
// moving volume records after mounting would redirect subsequent writes.
static BOOLEAN MountSystem(BOOLEAN cd, UINT32 id) {
    UINT32 start = 0, sectors = 0;
    int source = -2;
    if (cd && bootMedia) {
        if (memcmp(bootMedia+446,"EFS1",4)) return FALSE;
        memcpy(&start,bootMedia+450,4);
        memcpy(&sectors,bootMedia+454,4);
        if (!start || start>=bootSectors || !sectors || sectors>(bootSectors-start)/8) return FALSE;
        sectors*=8;
        systemEsp=0;
        espLength=start;
        source=-1;
        FsSerialPrintf("Boot media: firmware snapshot (%u sectors)\n",bootSectors);
    } else if (cd) {
        // El Torito boot record, catalog, then first EFI section entry.
        UINT8 block[2048];
        if (!IsoBlocks() || !DiskReadCdBlock(17, block) || block[0] ||
            memcmp(block+7, "EL TORITO SPECIFICATION", 23)) return FALSE;
        UINT32 catalog, lba;
        memcpy(&catalog, block+71, 4);
        if (catalog >= IsoBlocks() || !DiskReadCdBlock(catalog, block) ||
            block[65] != 0xef || block[96] != 0x88) return FALSE;
        memcpy(&lba, block+104, 4);
        if (lba >= IsoBlocks() || lba > UINT32_MAX/4 || !DiskReadCdBlock(lba, block) ||
            memcmp(block+446, "EFS1", 4)) return FALSE;
        systemEsp = lba*4;
        memcpy(&espLength, block+450, 4);
        memcpy(&sectors, block+454, 4);
        if (espLength > UINT32_MAX-systemEsp || sectors > UINT32_MAX/8) return FALSE;
        start = systemEsp + espLength;
        sectors *= 8;
        source = -1;
    } else {
        for (unsigned disk=0; disk<DiskCount(); ++disk) {
            MbrSector m;
            if (!ReadDisk(disk,0,1,&m) || m.Signature != 0xaa55) continue;
            if (m.Partitions[0].PartitionType == 0xee) {
                if (bootPair(disk,id,&start,&sectors,&systemEsp,&espLength)) {
                    if (source != -2) {
                        FsSerialPrintf("Duplicate boot EFS identifiers. Disconnect the duplicate disk.\n");
                        return FALSE;
                    }
                    source = disk;
                }
                continue;
            }
            // A chainloaded FAT VBR can be paired with a GRUB-owned MBR.
            int native=!memcmp(m.BootCode+432,"EFI64BL1",8);
            if (!native && !id) continue;
            for (unsigned j=0; j<4; ++j) {
                MbrPartition part=m.Partitions[j];
                if (part.PartitionType != 0xea || !part.StartLba ||
                    !ReadDisk(disk,part.StartLba,1,gSectorBuf) ||
                    memcmp(gSectorBuf,"EFS1",4) || (id && memcmp(gSectorBuf+64,&id,4))) continue;
                if (!native) {
                    int paired=0;
                    for (unsigned k=0;k<4;k++) {
                        MbrPartition a=m.Partitions[k];
                        if (a.PartitionType==0xef && a.StartLba<part.StartLba &&
                            a.SizeInSectors==part.StartLba-a.StartLba &&
                            ReadDisk(disk,a.StartLba,1,gSectorBuf) &&
                            !memcmp(gSectorBuf+432,"EFI64VB1",8)) paired=1;
                    }
                    if (!paired) continue;
                }
                if (source != -2) {
                    FsSerialPrintf("Duplicate boot EFS identifiers. Disconnect the duplicate disk.\n");
                    return FALSE;
                }
                source = disk;
                start = part.StartLba;
                sectors = part.SizeInSectors;
                for (unsigned k=0; k<4; ++k) {
                    MbrPartition esp=m.Partitions[k];
                    if (esp.PartitionType == 0xef && esp.StartLba < start && esp.SizeInSectors == start-esp.StartLba) {
                        systemEsp = esp.StartLba;
                        espLength = esp.SizeInSectors;
                    }
                }
            }
        }
    }
    if (source == -2) return FALSE;
    MountVolume(cd ? CD_DISK : (unsigned)source, start, sectors);
    if (!volumeCount || !volumes[0].efs) return FALSE;
    if (id && memcmp(efs_info(volumes[0].efs)->reserved,&id,4)) return FALSE;
    systemDisk = source;
    return TRUE;
}

BOOLEAN FsMount(BOOLEAN cdBoot, UINT32 volumeId, const void *media, UINT32 count) {
    for (unsigned i=0;i<DiskCount();i++) DiskInvalidate(i,0,UINT32_MAX);
    gReadSectors = ReadMountedSectors;
    gWriteSectors = WriteSectorsBuffered;
    if (cdBoot && media && count && count<=65536) {
        bootMedia=media;
        bootSectors=count;
    }
    if (!MountSystem(cdBoot, volumeId) && (cdBoot || volumeId)) {
        volumeCount = 0;
        return FALSE;
    }
    if (systemDisk >= 0) ScanDisk(systemDisk);
    for (unsigned disk=0; disk<DiskCount() && volumeCount<24; ++disk)
        if ((int)disk != systemDisk) ScanDisk(disk);
    volume = volumes;
    if (volumeCount && !MountChangeStore()) {
        FsSerialPrintf("Invalid EFI95 store or changed base FAT. C: unavailable.\n");
        volumeCount = 0;
    }
    if (volumeCount && !MountTmp()) {
        FsSerialPrintf("Cannot mount tmpfs\n");
        volumeCount = 0;
        return FALSE;
    }
    MountOsr();
    if (IsoBlocks() && volumeCount<24) {
        isoIndex=volumeCount;
        volumes[isoIndex]=(DiskVolume){.disk=CD_DISK,.offline=TRUE};
    }
    return volumeCount != 0;
}

// Present the same DOS attributes to directory lookups and absolute reads.
// Leave cached sectors untouched for subsequent read-modify-write operations.
static BOOLEAN ReadGuestSectors(UINT64 lba, UINT32 count, VOID *buffer) {
    if (!gReadSectors(lba, count, buffer)) return FALSE;
    for (VvfatReadOnly *ro = volume->readOnlyEntries; ro; ro = ro->next) {
        if (ro->lba < lba || ro->lba - lba >= count) continue;
        UINT8 *sector = (UINT8 *)buffer + (ro->lba - lba) * 512;
        ((FatDirItem *)(sector + ro->offset))->Attr |= 1;
    }
    return TRUE;
}

BOOLEAN FsReadVolumeSectors(UINT32 sector, UINT32 count, VOID *buffer) {
    if (volume->efs || !buffer || !count || sector >= volume->VolumeSectors || count > volume->VolumeSectors - sector)
        return FALSE;
    return ReadGuestSectors(volume->PartStartLba + sector, count, buffer);
}

// The BIOS numbers physical disks, while DOS letters enumerate partitions.
// Expose only disks with mounted FAT volumes and only their MBR and FAT ranges.
static BOOLEAN FirstFatOnDisk(unsigned i) {
    if (volumes[i].offline || volumes[i].efs) return FALSE;
    for (unsigned j = 0; j < i; ++j)
        if (!volumes[j].efs && volumes[i].disk == volumes[j].disk) return FALSE;
    return TRUE;
}

unsigned FsBiosDiskCount(void) {
    if (osrActive) return 1;
    unsigned count = 0;
    for (unsigned i = 0; i < volumeCount; ++i)
        if (FirstFatOnDisk(i)) ++count;
    return count;
}

static DiskVolume *BiosDisk(unsigned index) {
    if (osrActive) return index ? NULL : osrVolume;
    for (unsigned i = 0; i < volumeCount; ++i)
        if (FirstFatOnDisk(i) && !index--) return &volumes[i];
    return NULL;
}

BOOLEAN FsBiosGeometry(unsigned index, UINT32 *heads, UINT32 *track, UINT64 *size) {
    DiskVolume *first = BiosDisk(index);
    UINT8 boot[512];
    if (!first) return FALSE;
    DiskVolume *saved = volume;
    volume = first;
    BOOLEAN ok = FsReadVolumeSectors(0, 1, boot);
    volume = saved;
    if (!ok) return FALSE;
    *track = boot[24] | (boot[25] << 8);
    *heads = boot[26] | (boot[27] << 8);
    *size = 0;
    for (unsigned i = 0; i < volumeCount; i++) {
        DiskVolume *v = volumes + i;
        UINT64 end = v->PartStartLba + v->VolumeSectors;
        if (v->disk == first->disk && end > *size) *size = end;
    }
    return *track && *track <= 63 && *heads && *heads <= 256;
}

BOOLEAN FsPrepareWindows(unsigned drive) {
    if (!FsSelectFat(drive) || !FsFlushWrites()) return FALSE;
    if (volume == osrVolume) {
        osrActive = TRUE;
        return TRUE;
    }
    if (drive != 2) return FALSE;
    if (!volume->vvfat) return volume->installerDisk;
    if (volume->store) return TRUE;
    if (!volume->pages) {
        FsSerialPrintf("vvfat: Windows changes are session-only without EFI95 storage.\n");
        UINT32 count = (volume->VolumeSectors + PAGE_SECTORS - 1) / PAGE_SECTORS;
        volume->pages = calloc(count, sizeof(*volume->pages));
        if (!volume->pages) return FALSE;
    }
    while (volume->readOnlyEntries) {
        VvfatReadOnly *entry = volume->readOnlyEntries;
        UINT8 data[512];
        if (!ReadGuestSectors(entry->lba, 1, data) ||
            !gWriteSectors(entry->lba, 1, data)) return FALSE;
        volume->readOnlyEntries = entry->next;
        free(entry);
    }
    return TRUE;
}

// Only the dedicated OSR2 disk can replace its bootstrap.
BOOLEAN FsWriteStartupSectors(UINT64 lba, UINT32 count, const VOID *data) {
    if (!volumeCount || !data || !count) return FALSE;
    DiskVolume *system = BiosDisk(0);
    if (!system || system->efs) return FALSE;
    if (!lba) {
        UINT8 old[512];
        if (count != 1 || !system->PartStartLba ||
            !ReadDisk(system->disk, 0, 1, old)) return FALSE;
        if (!memcmp(old, data, sizeof old)) return TRUE;
        if (memcmp(old + 440, "EF95", 4) ||
            memcmp(old + 440, (const UINT8 *)data + 440, sizeof old - 440)) return FALSE;
        return WriteDisk(system->disk, 0, 1, data);
    }
    DiskVolume *saved = volume;
    volume = system;
    BOOLEAN ok = WithinVolume(lba, count);
    if (ok && volume->installerDisk && count <= 127) {
        // One BIOS request, one durable transfer on the dedicated image.
        LockWriteBuffer();
        InvalidateRange(lba, count);
        ok = FlushBufferedSectors(gWriteCount) && WriteDisk(volume->disk, lba, count, data);
        UnlockWriteBuffer();
    } else if (ok) {
        ok = gWriteSectors(lba, count, data) && FsFlushWrites();
    }
    volume = saved;
    return ok;
}

BOOLEAN FsBiosRead(unsigned index, UINT64 lba, UINT32 count, VOID *data) {
    DiskVolume *first = BiosDisk(index);
    if (!first || !count || !data) return FALSE;
    if (!lba && first->PartStartLba && count == 1)
        return ReadDisk(first->disk, 0, 1, data);
    DiskVolume *saved = volume;
    BOOLEAN ok = FALSE;
    for (unsigned i = 0; i < volumeCount; i++) {
        if (volumes[i].efs || volumes[i].disk != first->disk) continue;
        volume = volumes + i;
        if (WithinVolume(lba, count)) {
            ok = ReadGuestSectors(lba, count, data);
            break;
        }
    }
    volume = saved;
    return ok;
}

BOOLEAN FsGetVolumeLabel(CHAR8 label[12]) {
    if (volume->efs) { memcpy(label, "EFS        ", 12); return TRUE; }
    UINT32 cluster = volume->RootCluster;
    for (UINT32 n = 0; n < volume->TotalClusters; ++n) {
        UINT32 first = cluster ? ClusterToLba(cluster) : volume->RootDirStartLba;
        UINT32 count = cluster ? volume->SectorsPerClust : volume->RootDirSectors;
        for (UINT32 s = 0; s < count; ++s) {
            FatDirItem entries[16];
            if (!FsReadVolumeSectors(first + s, 1, entries)) return FALSE;
            for (UINT32 i = 0; i < 16; ++i) {
                const FatDirItem *item = &entries[i];
                if (!item->Name[0]) return FALSE;
                if ((UINT8)item->Name[0] == 0xe5 || item->Attr == FAT_ATTR_LFN ||
                    !(item->Attr & FAT_ATTR_VOLUME_ID)) continue;
                memcpy(label, item->Name, 11);
                label[11] = 0;
                for (int j = 10; j >= 0 && label[j] == ' '; --j) label[j] = 0;
                return TRUE;
            }
        }
        if (!cluster) break;
        cluster = ReadNextCluster(cluster);
        if (cluster < 2 || IsEoc(cluster)) break;
    }
    return FALSE;
}

// Count free clusters in sector-aligned chunks. 3072 bytes hold an
// integral number of entries for all three FAT formats.
// st_blocks uses 512-byte units. EFS tracks allocated extents explicitly.
UINT64 FsBlocks(const FsDirEntry *entry) {
    if (entry->IsCd) return ((UINT64)entry->FileSize+2047)/2048*4;
    if (!SelectVolume(entry->Drive)) return 0;
    Efs *fs = PathFs(entry->EfsPath);
    if (fs) {
        EfsInode inode;
        if (efs_stat(fs,entry->EfsPath,&inode)) return 0;
        return inode.allocated_blocks*8;
    }
    UINT32 sectors=volume->SectorsPerClust;
    if (entry->IsDirectory) {
        UINT32 c=entry->FirstCluster, n=0;
        while (c>=2 && c<volume->TotalClusters+2 && !IsEoc(c) && n<volume->TotalClusters) {
            n++;
            c=ReadNextCluster(c);
        }
        return (UINT64)n*sectors;
    }
    UINT32 unit=sectors*512;
    return ((UINT64)entry->FileSize+unit-1)/unit*sectors;
}

BOOLEAN FsVolumeSpace(unsigned drive, UINT32 *sectors, UINT32 *total, UINT32 *available) {
    if (drive == OS_TMPFS_DEV && tmpfs) {
        *sectors = EFS_BLOCK_SIZE / 512;
        *total = TMP_BLOCKS;
        if (available) *available = efs_info(tmpfs)->free_blocks;
    } else if (IsoBlocks() && drive == 2 + isoIndex) {
        *sectors = 4;
        *total = IsoBlocks();
        if (available) *available = 0;
    } else {
        if (!SelectVolume(drive)) return FALSE;
        *sectors = volume->SectorsPerClust;
        *total = volume->TotalClusters;
        if (volume->efs) {
            if (available) *available = efs_info(volume->efs)->free_blocks;
        } else if (available) {
            *available = 0;
            UINT8 data[3072];
            UINT32 bits = volume->FatType == FAT_TYPE_FAT12 ? 12 :
                          volume->FatType == FAT_TYPE_FAT16 ? 16 : 32;
            UINT32 batch = sizeof(data) * 8 / bits;
            UINT32 end = *total + 2;
            for (UINT32 start = 0; start < end; start += batch) {
                UINT32 n = end - start < batch ? end - start : batch;
                if (!FsReadVolumeSectors(volume->FatStartLba + (start / batch) * 6,
                                         (n * bits + 4095) / 4096, data)) return FALSE;
                for (UINT32 i = start ? 0 : 2; i < n; ++i) {
                    const UINT8 *p = data + i * bits / 8;
                    UINT32 value = p[0] | (p[1] << 8);
                    if (bits == 12) value = i & 1 ? value >> 4 : value & 4095;
                    if (bits == 32) value |= (p[2] << 16) | ((p[3] & 15) << 24);
                    if (!value) ++*available;
                }
            }
        }
    }
    return TRUE;
}

BOOLEAN FsGetSpace(unsigned drive, UINT32 *sectors, UINT32 *total, UINT32 *available) {
    if (!FsVolumeSpace(drive,sectors,total,available)) return FALSE;
    // DOS exposes 16-bit cluster counts. Group large volumes into larger
    // allocation units for the free-space query.
    while (*total > 65535 && *sectors <= 16384) {
        *sectors *= 2;
        *total /= 2;
        if (available) *available /= 2;
    }
    if (*total > 65535) *total = 65535;
    if (available && *available > *total) *available = *total;
    return TRUE;
}

// QEMU vvfat_write indexes its directory without subtracting the root
// sector offset when checking read-only entries. Sending even one such
// entry can abort QEMU. Keep this bit per slot for the mount lifetime.
// vvfat regenerates DOS attributes from the host directory at each boot.
static BOOLEAN WriteEntryAttributes(const FsDirEntry *entry, UINT8 attr) {
    UINT64 lba = entry->DirEntryLba;
    UINT32 offset = entry->DirEntryOffset;
    FatDirItem *item = (FatDirItem *)(gSectorBuf + offset);
    item->Attr = attr;
    if (!volume->vvfat || volume->store || volume->pages) return gWriteSectors(lba, 1, gSectorBuf);

    VvfatReadOnly **slot = &volume->readOnlyEntries;
    while (*slot && ((*slot)->lba != lba || (*slot)->offset != offset))
        slot = &(*slot)->next;
    VvfatReadOnly *added = NULL;
    if ((attr & 1) && !*slot) {
        added = malloc(sizeof(*added));
        if (!added) return FALSE;
        *added = (VvfatReadOnly){NULL, lba, offset};
    }
    item->Attr &= ~1;
    if (!gWriteSectors(lba, 1, gSectorBuf)) {
        free(added);
        return FALSE;
    }
    if (added) *slot = added;
    if (!(attr & 1) && *slot) {
        VvfatReadOnly *removed = *slot;
        *slot = removed->next;
        free(removed);
    }
    return TRUE;
}

static UINT32 ParseDirSector(
    const UINT8 *sector,
    UINT64 sectorLba,
    FsDirEntry *OutEntries,
    UINT32 MaxEntries,
    UINT32 count,
    LfnState *lfnState,
    BOOLEAN *OutDone,
    BOOLEAN hideTmp
) {
    const FatDirItem *items = (const FatDirItem *) sector;
    for (UINT32 i = 0; i < 16 && count < MaxEntries; i++) {
        UINT8 firstByte = (UINT8) items[i].Name[0];
        if (firstByte == 0x00) {
            *OutDone = TRUE;
            return count;
        }
        if (firstByte == 0xE5) {
            LfnReset(lfnState);
            continue;
        }
        // Accumulate VFAT 0x0F Long File Name fragments
        if (items[i].Attr == FAT_ATTR_LFN) {
            LfnConsumeEntry(lfnState, (const FatLfnItem *) &items[i]);
            continue;
        }
        if (items[i].Attr & FAT_ATTR_VOLUME_ID) {
            LfnReset(lfnState);
            continue;
        }
        FsDirEntry *dst = &OutEntries[count++];
        memset(dst, 0, sizeof(*dst));
        dst->Drive = 2 + (volume - volumes);
        dst->IsCd = FALSE;
        dst->DirEntryLba    = sectorLba;
        dst->DirEntryOffset = i * 32;
        Format83Name(items[i].Name, dst->Name);
        // Attach reconstructed LongName if its checksum matches this 8.3 entry
        if (lfnState->Active &&
            lfnState->Buffer[0] != '\0' &&
            lfnState->Checksum == ComputeLfnChecksum(items[i].Name)) {
            strncpy((char *) dst->LongName, (const char *) lfnState->Buffer, sizeof(dst->LongName) - 1);
            dst->LongName[sizeof(dst->LongName) - 1] = '\0';
        } else {
            strcpy((char *) dst->LongName, (const char *) dst->Name);
        }
        LfnReset(lfnState);
        if (hideTmp && !strcasecmp((char *)dst->LongName,"tmp")) {
            --count;
            continue;
        }
        dst->Attributes = items[i].Attr;
        dst->FileSize = items[i].FileSize;
        dst->WriteTime = items[i].WrtTime;
        dst->WriteDate = items[i].WrtDate;
        dst->IsDirectory = (items[i].Attr & FAT_ATTR_DIRECTORY) != 0;
        if (volume->FatType == FAT_TYPE_FAT32) {
            dst->FirstCluster = ((UINT32) items[i].FirstClusterHi << 16) | items[i].FirstClusterLo;
        } else {
            dst->FirstCluster = items[i].FirstClusterLo;
        }
    }
    return count;
}

static BOOLEAN EfsEntry(const char *path, FsDirEntry *out) {
    EfsInode inode;
    Efs *fs = PathFs(path);
    uint32_t id;
    if (efs_stat_id(fs, path, &inode, &id) || inode.size_bytes > UINT32_MAX) return FALSE;
    memset(out, 0, sizeof(*out));
    out->EfsInodeNumber = id;
    out->EfsLinks=1+inode.extra_links;
    out->Drive = 2 + (volume - volumes);
    out->IsDirectory = inode.mode == EFS_DIR;
    out->Attributes = out->IsDirectory ? 0x10 : 0x20;
    if (fs != tmpfs && volume->disk == CD_DISK) out->Attributes |= 1;
    out->FileSize = out->IsDirectory ? 0 : (UINT32)inode.size_bytes;
    out->uid=inode.uid;
    out->gid=inode.gid;
    out->flags=inode.flags;
    const char *dot=strrchr(path,'.');
    // Before EFS_PERMISSIONS, zero reserved fields meant a DOS image.
    out->permissions=inode.flags&EFS_PERMISSIONS ? inode.permissions :
        !strcasecmp(path,"/etc/passwd") ? 0600 :
        out->IsDirectory || (dot && !strcasecmp(dot,".exe")) ? 0755 : 0644;
    out->EfsModified = inode.modified_ts;
    out->EfsCreated = inode.created_ts;
    strcpy(out->EfsPath, path);
    const char *leaf = strrchr(path, '/');
    leaf = leaf && leaf[1] ? leaf + 1 : path;
    strcpy((char *)out->LongName, leaf);
    if (strlen(leaf) < sizeof(out->Name)) strcpy((char *)out->Name, leaf);
    return TRUE;
}

UINT32 FsListDir(const FsDirEntry *dir, FsDirEntry *OutEntries, UINT32 MaxEntries) {
    if (!dir || !dir->IsDirectory || !OutEntries) return 0;
    if (dir->IsCd) return IsoList(dir, OutEntries, MaxEntries);
    if (!SelectVolume(dir->Drive)) return 0;
    Efs *fs = PathFs(dir->EfsPath);
    BOOLEAN root = dir->Drive == 2 && !strcmp((char *)dir->Name, "/");
    UINT32 count = 0;
    if (root && MaxEntries && EfsEntry("/tmp", OutEntries)) ++count;
    if (fs) {
        uint64_t cursor = 0;
        EfsDirEntry item;
        UINT32 n = count;
        while (n < MaxEntries && efs_readdir(fs, dir->EfsPath, &cursor, &item) > 0) {
            if (root && !strcasecmp(item.name, "tmp")) continue;
            char path[256];
            int len = snprintf(path, sizeof(path), "%s%s%s", dir->EfsPath,
                               dir->EfsPath[1] ? "/" : "", item.name);
            if (len > 0 && len < (int)sizeof(path) && EfsEntry(path, &OutEntries[n])) ++n;
        }
        return n;
    }
    UINT32 DirCluster = dir->FirstCluster;
    if (volume->FatType == FAT_TYPE_NONE || !OutEntries || MaxEntries == 0) return 0;
    BOOLEAN done = FALSE;
    LfnState lfnState;
    LfnReset(&lfnState);
    if (DirCluster == 0 && (volume->FatType == FAT_TYPE_FAT12 || volume->FatType == FAT_TYPE_FAT16)) {
        for (UINT32 s = 0; s < volume->RootDirSectors && count < MaxEntries && !done; s++) {
            UINT64 lba = volume->PartStartLba + volume->RootDirStartLba + s;
            if (!ReadGuestSectors(lba, 1, gSectorBuf)) break;
            count = ParseDirSector(gSectorBuf, lba, OutEntries, MaxEntries, count, &lfnState, &done, root);
        }
        return count;
    }

    UINT32 cluster = (DirCluster == 0) ? volume->RootCluster : DirCluster;
    while (cluster >= 2 && !IsEoc(cluster) && count < MaxEntries && !done) {
        UINT32 firstLba = ClusterToLba(cluster);
        for (UINT32 s = 0; s < volume->SectorsPerClust && count < MaxEntries && !done; s++) {
            UINT64 lba = volume->PartStartLba + firstLba + s;
            if (!ReadGuestSectors(lba, 1, gSectorBuf)) return count;
            count = ParseDirSector(gSectorBuf, lba, OutEntries, MaxEntries, count, &lfnState, &done, root);
        }
        cluster = ReadNextCluster(cluster);
    }
    return count;
}

static BOOLEAN FindEntryInDir(UINT32 dirCluster, const CHAR8 *name, FsDirEntry *found) {
    LfnState lfnState;
    FsDirEntry entries[16];
    BOOLEAN done = FALSE;
    LfnReset(&lfnState);

    if (dirCluster == 0 && (volume->FatType == FAT_TYPE_FAT12 || volume->FatType == FAT_TYPE_FAT16)) {
        for (UINT32 s = 0; s < volume->RootDirSectors && !done; s++) {
            UINT64 lba = volume->PartStartLba + volume->RootDirStartLba + s;
            if (!ReadGuestSectors(lba, 1, gSectorBuf)) return FALSE;
            UINT32 count = ParseDirSector(gSectorBuf, lba, entries, 16, 0, &lfnState, &done, FALSE);
            for (UINT32 i = 0; i < count; i++) {
                if (NameEqualsIgnoreCase(entries[i].Name, name) ||
                    NameEqualsIgnoreCase(entries[i].LongName, name)) {
                    *found = entries[i];
                    return TRUE;
                }
            }
        }
        return FALSE;
    }

    UINT32 cluster = (dirCluster == 0) ? volume->RootCluster : dirCluster;
    while (cluster >= 2 && !IsEoc(cluster) && !done) {
        UINT32 firstLba = ClusterToLba(cluster);
        for (UINT32 s = 0; s < volume->SectorsPerClust && !done; s++) {
            UINT64 lba = volume->PartStartLba + firstLba + s;
            if (!ReadGuestSectors(lba, 1, gSectorBuf)) return FALSE;
            UINT32 count = ParseDirSector(gSectorBuf, lba, entries, 16, 0, &lfnState, &done, FALSE);
            for (UINT32 i = 0; i < count; i++) {
                if (NameEqualsIgnoreCase(entries[i].Name, name) ||
                    NameEqualsIgnoreCase(entries[i].LongName, name)) {
                    *found = entries[i];
                    return TRUE;
                }
            }
        }
        cluster = ReadNextCluster(cluster);
    }
    return FALSE;
}

BOOLEAN FsFindPath(const CHAR8 *Path, FsDirEntry *OutEntry) {
    char resolved[256];
    if (!OutEntry || !FsResolvePath((const char *)Path, resolved)) return FALSE;
    unsigned drive = resolved[0] - 'A';
    if (!SelectVolume(drive)) return IsoFind(resolved + 3, OutEntry);
    if (PathFs(resolved + 2)) return EfsEntry(resolved + 2, OutEntry);
    if (volume->FatType == FAT_TYPE_NONE) return FALSE;
    const CHAR8 *normalized = (const CHAR8 *)resolved + 2;
    if (!resolved[3]) {
        memset(OutEntry, 0, sizeof(FsDirEntry));
        OutEntry->Drive = 2 + (volume - volumes);
        strcpy((char *)OutEntry->Name, "/");
        strcpy((char *)OutEntry->LongName, "/");
        OutEntry->IsDirectory = TRUE;
        OutEntry->FirstCluster = 0;
        return TRUE;
    }

    const CHAR8 *p = normalized;
    while (*p == '\\' || *p == '/') p++;
    if (*p == '\0') return FALSE;

    UINT32 currentDirCluster = 0;
    static CHAR8 component[256];

    while (*p) {
        UINT32 len = 0;
        while (*p && *p != '\\' && *p != '/') {
            if (len < 255) component[len++] = *p;
            p++;
        }
        component[len] = '\0';
        while (*p == '\\' || *p == '/') p++;

        if (strcmp((const char *) component, ".") == 0) {
            if (*p == '\0') {
                // "." at root or subdir
                memset(OutEntry, 0, sizeof(FsDirEntry));
                OutEntry->Drive = 2 + (volume - volumes);
                strcpy((char *) OutEntry->Name, ".");
                strcpy((char *) OutEntry->LongName, ".");
                OutEntry->FirstCluster = currentDirCluster;
                OutEntry->IsDirectory = TRUE;
                return TRUE;
            }
            continue;
        }

        BOOLEAN isLast = (*p == '\0');
        FsDirEntry entry;
        if (!FindEntryInDir(currentDirCluster, component, &entry)) return FALSE;
        if (isLast) {
            *OutEntry = entry;
            return TRUE;
        }
        if (!entry.IsDirectory) return FALSE;
        currentDirCluster = entry.FirstCluster;
    }

    return FALSE;
}

UINT32 FsReadFile(const FsDirEntry *Entry, VOID *Buffer, UINT32 MaxBytes) {
    if (Entry && Entry->IsCd && Buffer) return IsoRead(Entry, 0, Buffer, MaxBytes);
    if (!Entry || !SelectVolume(Entry->Drive)) return 0;
    Efs *fs = PathFs(Entry->EfsPath);
    if (fs) {
        size_t got;
        return efs_read(fs, Entry->EfsPath, 0, Buffer, MaxBytes, &got) ? 0 : (UINT32)got;
    }
    if (volume->FatType == FAT_TYPE_NONE || Entry->IsDirectory || !Buffer || MaxBytes == 0) return 0;
    UINT32 toRead = (Entry->FileSize < MaxBytes) ? Entry->FileSize : MaxBytes;
    UINT32 bytesRead = 0;
    UINT32 cluster = Entry->FirstCluster;
    UINT8 *dst = (UINT8 *) Buffer;
    while (cluster >= 2 && !IsEoc(cluster) && bytesRead < toRead) {
        UINT32 firstLba = ClusterToLba(cluster);
        UINT32 clusterBytes = volume->SectorsPerClust * 512;
        UINT32 chunk = toRead - bytesRead;
        UINT32 capacity = clusterBytes;
        // Follow contiguous FAT runs up to the controller request limit.
        UINT32 next = 0;
        while (chunk > capacity) {
            next = ReadNextCluster(cluster);
            if (next != cluster + 1 || IsEoc(next) || next >= volume->TotalClusters + 2 ||
                capacity + clusterBytes > 255 * 512) break;
            cluster = next;
            capacity += clusterBytes;
        }
        if (chunk > capacity) chunk = capacity;
        UINT32 fullSectors = chunk / 512;
        if (fullSectors) {
            if (!gReadSectors(volume->PartStartLba + firstLba, fullSectors, dst + bytesRead)) return bytesRead;
            bytesRead += fullSectors * 512;
        }
        UINT32 tail = chunk & 511;
        if (tail) {
            if (!gReadSectors(volume->PartStartLba + firstLba + fullSectors, 1, gSectorBuf)) return bytesRead;
            memcpy(dst + bytesRead, gSectorBuf, tail);
            bytesRead += tail;
        }
        cluster = next;
    }
    return bytesRead;
}

static UINT32 EocMarker(void) {
    if (volume->FatType == FAT_TYPE_FAT12) return 0x0FFFU;
    return (volume->FatType == FAT_TYPE_FAT16) ? 0xFFFFU : 0x0FFFFFFFU;
}

static BOOLEAN WriteFatEntry(UINT32 cluster, UINT32 value) {
    if (!gWriteSectors || !gReadSectors || cluster < 2) return FALSE;
    for (UINT8 f = 0; f < volume->NumFats; f++) {
        UINT32 fatBase = volume->FatStartLba + (UINT32)f * volume->FatSize;
        if (volume->FatType == FAT_TYPE_FAT12) {
            UINT32 fatOffset = cluster + (cluster / 2);
            UINT32 fatSector = fatBase + (fatOffset / 512);
            UINT32 entOffset = fatOffset % 512;
            UINT8 packed[1024];
            if (!gReadSectors(volume->PartStartLba + fatSector, 1, packed)) return FALSE;
            if (entOffset == 511) {
                if (!gReadSectors(volume->PartStartLba + fatSector + 1, 1, packed + 512)) return FALSE;
            }
            UINT16 old = (UINT16)packed[entOffset] | ((UINT16)packed[entOffset + 1] << 8);
            UINT16 val = (cluster & 1)
                ? (UINT16)((old & 0x000FU) | ((value & 0x0FFFU) << 4))
                : (UINT16)((old & 0xF000U) | (value & 0x0FFFU));
            packed[entOffset] = (UINT8)val;
            packed[entOffset + 1] = (UINT8)(val >> 8);
            if (!gWriteSectors(volume->PartStartLba + fatSector, 1, packed)) return FALSE;
            if (entOffset == 511 && !gWriteSectors(volume->PartStartLba + fatSector + 1, 1, packed + 512)) return FALSE;
        } else if (volume->FatType == FAT_TYPE_FAT16) {
            UINT32 fatOffset = cluster * 2;
            UINT32 fatSector = fatBase + (fatOffset / 512);
            UINT32 entOffset = fatOffset % 512;
            if (!gReadSectors(volume->PartStartLba + fatSector, 1, gSectorBuf)) return FALSE;
            *(UINT16 *)(gSectorBuf + entOffset) = (UINT16)(value & 0xFFFFU);
            if (!gWriteSectors(volume->PartStartLba + fatSector, 1, gSectorBuf)) return FALSE;
        } else if (volume->FatType == FAT_TYPE_FAT32) {
            UINT32 fatOffset = cluster * 4;
            UINT32 fatSector = fatBase + (fatOffset / 512);
            UINT32 entOffset = fatOffset % 512;
            if (!gReadSectors(volume->PartStartLba + fatSector, 1, gSectorBuf)) return FALSE;
            UINT32 prev = *(UINT32 *)(gSectorBuf + entOffset);
            *(UINT32 *)(gSectorBuf + entOffset) = (prev & 0xF0000000U) | (value & 0x0FFFFFFFU);
            if (!gWriteSectors(volume->PartStartLba + fatSector, 1, gSectorBuf)) return FALSE;
        } else {
            return FALSE;
        }
    }
    return TRUE;
}

static UINT32 AllocCluster(BOOLEAN zeroFill, UINT32 preferred) {
    UINT32 maxClust = volume->TotalClusters + 2;
    // Prefer the old directory mapping only if that cluster is still free.
    UINT32 start = volume->NextFreeCluster;
    if (preferred >= 2 && preferred < maxClust && !ReadNextCluster(preferred))
        start = preferred;
    if (start < 2 || start >= maxClust) start = 2;
    for (UINT32 pass = 0; pass < 2; pass++) {
        UINT32 begin = pass == 0 ? start : 2;
        UINT32 end = pass == 0 ? maxClust : start;
        for (UINT32 c = begin; c < end; c++) {
            UINT32 next = ReadNextCluster(c);
            if (next == 0) {
                if (!WriteFatEntry(c, EocMarker())) return 0;
                if (zeroFill) {
                    memset(gSectorBuf, 0, 512);
                    UINT32 firstLba = ClusterToLba(c);
                    for (UINT32 s = 0; s < volume->SectorsPerClust; s++) {
                        if (!gWriteSectors(volume->PartStartLba + firstLba + s, 1, gSectorBuf)) return 0;
                    }
                }
                if (c != preferred || c >= volume->NextFreeCluster) volume->NextFreeCluster = c + 1;
                if (volume->NextFreeCluster >= maxClust) volume->NextFreeCluster = 2;
                return c;
            }
        }
    }
    return 0;
}

static void FreeClusterChain(UINT32 startCluster) {
    UINT32 c = startCluster;
    while (c >= 2 && !IsEoc(c)) {
        UINT32 next = ReadNextCluster(c);
        WriteFatEntry(c, 0);
        // vvfat can defer deletion until the next create. Even before the
        // first allocation since mount, skip the retiring file's clusters
        // until the free-space search wraps around.
        if (c >= volume->NextFreeCluster) volume->NextFreeCluster = c + 1;
        c = next;
    }
}

static void Build83Name(const CHAR8 *name, CHAR8 out11[11]) {
    memset(out11, ' ', 11);
    const CHAR8 *dot = (const CHAR8 *)strrchr((const char *)name, '.');
    size_t baseLen = dot ? (size_t)(dot - name) : strlen((const char *)name);
    size_t bi = 0;
    for (size_t i = 0; i < baseLen && bi < 8; i++) {
        CHAR8 c = (CHAR8)toupper((unsigned char)name[i]);
        if (c == ' ' || c == '.') continue;
        out11[bi++] = c;
    }
    if (dot && dot[1]) {
        size_t ei = 0;
        for (size_t i = 1; dot[i] && ei < 3; i++) {
            CHAR8 c = (CHAR8)toupper((unsigned char)dot[i]);
            if (c == ' ' || c == '.') continue;
            out11[8 + ei++] = c;
        }
    }
}

static BOOLEAN ResolveParentAndName(const CHAR8 *Path, UINT32 *OutParentCluster, CHAR8 OutLeaf[256]) {
    CHAR8 fullPath[256];
    if (!FsResolvePath((const char *)Path, (char *)fullPath) || !FsSelectFat(fullPath[0] - 'A')) return FALSE;
    size_t len = strlen((const char *)fullPath);
    while (len > 1 && fullPath[len - 1] == '/') fullPath[--len] = '\0';

    char *lastSlash = strrchr((char *)fullPath, '/');
    if (!lastSlash || lastSlash[1] == '\0') return FALSE;

    strncpy((char *)OutLeaf, lastSlash + 1, 255);
    OutLeaf[255] = '\0';

    if (lastSlash == (char *)fullPath + 2) {
        *OutParentCluster = (volume->FatType == FAT_TYPE_FAT32) ? volume->RootCluster : 0;
        return TRUE;
    }
    *lastSlash = '\0';
    FsDirEntry parentEntry;
    if (!FsFindPath(fullPath, &parentEntry) || !parentEntry.IsDirectory) return FALSE;
    *OutParentCluster = parentEntry.FirstCluster;
    return TRUE;
}

static BOOLEAN AllocDirSlot(UINT32 dirCluster, UINT64 *OutLba, UINT32 *OutOffset) {
    if (dirCluster == 0 && (volume->FatType == FAT_TYPE_FAT12 || volume->FatType == FAT_TYPE_FAT16)) {
        for (UINT32 s = 0; s < volume->RootDirSectors; s++) {
            UINT64 lba = volume->PartStartLba + volume->RootDirStartLba + s;
            if (!gReadSectors(lba, 1, gSectorBuf)) return FALSE;
            FatDirItem *items = (FatDirItem *)gSectorBuf;
            for (UINT32 i = 0; i < 16; i++) {
                UINT8 b = (UINT8)items[i].Name[0];
                if (b == 0x00 || b == 0xE5) {
                    *OutLba = lba;
                    *OutOffset = i * 32;
                    return TRUE;
                }
            }
        }
        return FALSE;
    }

    UINT32 cluster = (dirCluster == 0) ? volume->RootCluster : dirCluster;
    UINT32 prevCluster = 0;
    while (cluster >= 2 && !IsEoc(cluster)) {
        UINT32 firstLba = ClusterToLba(cluster);
        for (UINT32 s = 0; s < volume->SectorsPerClust; s++) {
            UINT64 lba = volume->PartStartLba + firstLba + s;
            if (!gReadSectors(lba, 1, gSectorBuf)) return FALSE;
            FatDirItem *items = (FatDirItem *)gSectorBuf;
            for (UINT32 i = 0; i < 16; i++) {
                UINT8 b = (UINT8)items[i].Name[0];
                if (b == 0x00 || b == 0xE5) {
                    *OutLba = lba;
                    *OutOffset = i * 32;
                    return TRUE;
                }
            }
        }
        prevCluster = cluster;
        cluster = ReadNextCluster(cluster);
    }

    // QEMU vvfat can abort while committing a second directory cluster,
    // even if it is contiguous. Only extend through a sector overlay there.
    if (volume->vvfat && !volume->store && !volume->pages) {
        FsSerialPrintf("vvfat: directory full. Prepare EFI95 storage for larger directories.\n");
        return FALSE;
    }
    UINT32 newCluster = AllocCluster(TRUE, 0);
    if (newCluster == 0) return FALSE;
    if (prevCluster >= 2 && !WriteFatEntry(prevCluster, newCluster)) return FALSE;
    *OutLba = volume->PartStartLba + ClusterToLba(newCluster);
    *OutOffset = 0;
    return TRUE;
}

static void SetFatWriteTime(FatDirItem *item) {
    // FAT dates start in 1980. Keep the directory record consistent with
    // DOS FindFirst even when no usable wall clock is available.
    time_t now = time(NULL);
    struct tm local;
    UINT16 date = 0x21, clock = 0;
    if (localtime_r(&now, &local) && local.tm_year >= 80 && local.tm_year <= 207) {
        date = ((local.tm_year - 80) << 9) | ((local.tm_mon + 1) << 5) | local.tm_mday;
        clock = (local.tm_hour << 11) | (local.tm_min << 5) | (local.tm_sec / 2);
    }
    item->WrtDate = date;
    item->WrtTime = clock;
}

BOOLEAN FsCreatePath(const CHAR8 *Path, BOOLEAN IsDirectory, FsDirEntry *OutEntry) {
    return FsCreateMode(Path,IsDirectory,OutEntry,IsDirectory ? 0755 : 0644);
}

BOOLEAN FsCreateMode(const CHAR8 *Path, BOOLEAN IsDirectory, FsDirEntry *OutEntry,unsigned mode) {
    if (FsIsCdPath((const char *)Path)) return FALSE;
    if (!gWriteSectors || !gReadSectors || !Path) return FALSE;

    FsDirEntry existing;
    if (FsFindPath(Path, &existing)) {
        if (OutEntry) *OutEntry = existing;
        return TRUE;
    }

    char resolved[256];
    if (!FsResolvePath((const char *)Path, resolved) || !SelectVolume(resolved[0]-'A')) return FALSE;
    Efs *fs = PathFs(resolved + 2);
    if (fs) {
        if (efs_create_as(fs,resolved+2,IsDirectory ? EFS_DIR : EFS_FILE,UserUid(),UserGid(),mode&0777)) return FALSE;
        return !OutEntry || EfsEntry(resolved+2, OutEntry);
    }
    UINT32 parentCluster = 0;
    static CHAR8 leaf[256];
    if (!ResolveParentAndName(Path, &parentCluster, leaf)) return FALSE;

    UINT32 firstCluster = 0;
    if (IsDirectory) {
        firstCluster = AllocCluster(TRUE, volume->LastFreedDirectory);
        volume->LastFreedDirectory = 0;
        if (firstCluster == 0) return FALSE;
        // Initialize "." and ".." entries inside the new directory cluster
        memset(gSectorBuf, 0, 512);
        FatDirItem *dot = (FatDirItem *)gSectorBuf;
        memset(dot[0].Name, ' ', 11);
        dot[0].Name[0] = '.';
        dot[0].Attr = FAT_ATTR_DIRECTORY;
        dot[0].FirstClusterHi = (UINT16)(firstCluster >> 16);
        dot[0].FirstClusterLo = (UINT16)(firstCluster & 0xFFFF);

        memset(dot[1].Name, ' ', 11);
        dot[1].Name[0] = '.';
        dot[1].Name[1] = '.';
        dot[1].Attr = FAT_ATTR_DIRECTORY;
        UINT32 parentDotClust = (volume->FatType == FAT_TYPE_FAT32 && parentCluster == volume->RootCluster) ? 0 : parentCluster;
        dot[1].FirstClusterHi = (UINT16)(parentDotClust >> 16);
        dot[1].FirstClusterLo = (UINT16)(parentDotClust & 0xFFFF);

        if (!gWriteSectors(volume->PartStartLba + ClusterToLba(firstCluster), 1, gSectorBuf)) return FALSE;
    }

    UINT64 slotLba = 0;
    UINT32 slotOffset = 0;
    if (!AllocDirSlot(parentCluster, &slotLba, &slotOffset)) return FALSE;
    if (!gReadSectors(slotLba, 1, gSectorBuf)) return FALSE;

    FatDirItem *item = (FatDirItem *)(gSectorBuf + slotOffset);
    memset(item, 0, sizeof(FatDirItem));
    Build83Name(leaf, item->Name);
    SetFatWriteTime(item);
    item->CrtDate = item->LstAccDate = item->WrtDate;
    item->CrtTime = item->WrtTime;
    item->Attr = IsDirectory ? FAT_ATTR_DIRECTORY : 0x20;
    item->FirstClusterHi = (UINT16)(firstCluster >> 16);
    item->FirstClusterLo = (UINT16)(firstCluster & 0xFFFF);
    item->FileSize = 0;

    if (!gWriteSectors(slotLba, 1, gSectorBuf)) return FALSE;

    if (OutEntry) {
        memset(OutEntry, 0, sizeof(FsDirEntry));
        OutEntry->Drive = 2 + (volume - volumes);
        Format83Name(item->Name, OutEntry->Name);
        strcpy((char *)OutEntry->LongName, (char *)OutEntry->Name);
        OutEntry->Attributes     = item->Attr;
        OutEntry->FirstCluster   = firstCluster;
        OutEntry->FileSize       = 0;
        OutEntry->WriteTime      = item->WrtTime;
        OutEntry->WriteDate      = item->WrtDate;
        OutEntry->IsDirectory    = IsDirectory;
        OutEntry->DirEntryLba    = slotLba;
        OutEntry->DirEntryOffset = slotOffset;
    }
    return TRUE;
}

static BOOLEAN WriteFileSectors(UINT64 lba, UINT32 count, const VOID *data) {
    if (volume->store || volume->pages) return gWriteSectors(lba, count, data);
    return WriteDisk(volume->disk, lba, count, data);
}

BOOLEAN FsWriteFile(FsDirEntry *Entry, const VOID *Buffer, UINT32 Size) {
    if (!Entry || Entry->IsCd || !SelectVolume(Entry->Drive)) return FALSE;
    if (!gWriteSectors || !gReadSectors || Entry->IsDirectory) return FALSE;
    if (Size && !Buffer) return FALSE;
    Efs *fs = PathFs(Entry->EfsPath);
    if (fs) {
        if (efs_write(fs, Entry->EfsPath, 0, Buffer, Size) ||
            efs_truncate(fs, Entry->EfsPath, Size)) return FALSE;
        Entry->FileSize = Size;
        return TRUE;
    }
    UINT32 oldFirstCluster = Entry->FirstCluster;
    UINT32 clusterBytes = volume->SectorsPerClust * 512;
    if (Size == 0) {
        if (Entry->DirEntryLba > 0) {
            if (!gReadSectors(Entry->DirEntryLba, 1, gSectorBuf)) return FALSE;
            FatDirItem *item = (FatDirItem *)(gSectorBuf + Entry->DirEntryOffset);
            item->FirstClusterHi = 0;
            item->FirstClusterLo = 0;
            item->FileSize = 0;
            if (!gWriteSectors(Entry->DirEntryLba, 1, gSectorBuf)) return FALSE;
        }
        if (oldFirstCluster >= 2 && !IsEoc(oldFirstCluster)) FreeClusterChain(oldFirstCluster);
        Entry->FirstCluster = 0;
        Entry->FileSize = 0;
        return TRUE;
    }
    if (clusterBytes == 0) return FALSE;

    UINT32 needed = (Size - 1) / clusterBytes + 1;
    if ((UINT64)needed * sizeof(UINT32) > SIZE_MAX) return FALSE;
    UINT32 *clusters = (UINT32 *)HeapTryAlloc((size_t)needed * sizeof(UINT32));
    if (!clusters) return FALSE;

    // Keep the first cluster stable across resizes. vvfat identifies a
    // host file by this mapping and may unlink a replacement at the same
    // path when it later commits the deletion of the original chain.
    UINT32 count = 0, current = oldFirstCluster;
    while (count < needed && current >= 2 && !IsEoc(current)) {
        if (current >= volume->TotalClusters + 2) { free(clusters); return FALSE; }
        clusters[count++] = current;
        current = ReadNextCluster(current);
    }
    UINT32 firstNew = count;
    BOOLEAN shrinking = current >= 2 && !IsEoc(current);
    BOOLEAN published = FALSE, linked = FALSE;
    while (count < needed) {
        UINT32 allocated = AllocCluster(FALSE, 0);
        if (allocated < 2) goto fail;
        clusters[count++] = allocated;
    }

    // Build the extension before linking it to the existing prefix.
    for (UINT32 i = firstNew; i + 1 < needed; i++) {
        if (!WriteFatEntry(clusters[i], clusters[i + 1])) goto fail;
    }
    if (firstNew && (firstNew < needed || shrinking)) {
        UINT32 next = shrinking ? EocMarker() : clusters[firstNew];
        if (!WriteFatEntry(clusters[firstNew - 1], next)) goto fail;
        linked = TRUE;
    }
    if (firstNew < needed || shrinking) {
        for (UINT32 i = 0; i < needed; i++) {
            UINT32 actual = ReadNextCluster(clusters[i]);
            if (i + 1 < needed ? actual != clusters[i + 1] : !IsEoc(actual)) goto fail;
        }
    }

    // Publish a valid cluster chain and size before its data sectors. vvfat
    // drops writes to clusters that have no visible file mapping; subsequent
    // writes then land in the host file instead of disappearing at commit.
    if (Entry->DirEntryLba > 0) {
        if (!gReadSectors(Entry->DirEntryLba, 1, gSectorBuf)) goto fail;
        FatDirItem *item = (FatDirItem *)(gSectorBuf + Entry->DirEntryOffset);
        item->FirstClusterHi = (UINT16)(clusters[0] >> 16);
        item->FirstClusterLo = (UINT16)(clusters[0] & 0xFFFF);
        item->FileSize = Size;
        if (!gWriteSectors(Entry->DirEntryLba, 1, gSectorBuf)) goto fail;
    }
    published = TRUE;
    if (shrinking) FreeClusterChain(current);
    Entry->FirstCluster = clusters[0];
    Entry->FileSize = Size;
    if (!FsFlushWrites()) goto fail;

    const UINT8 *src = (const UINT8 *)Buffer;
    UINT32 bytesWritten = 0;
    for (UINT32 i = 0; i < needed; i++) {
        UINT32 firstLba = ClusterToLba(clusters[i]);
        UINT32 capacity = clusterBytes;
        while (volume->installerDisk && i + 1 < needed && capacity + clusterBytes <= 255 * 512 &&
               clusters[i + 1] == clusters[i] + 1) {
            ++i;
            capacity += clusterBytes;
        }
        UINT32 chunk = Size - bytesWritten;
        if (chunk > capacity) chunk = capacity;
        UINT32 fullSectors = chunk / 512;
        if (!WithinVolume(volume->PartStartLba + firstLba, (chunk + 511) / 512)) goto fail;
        UINT64 lba = volume->PartStartLba + firstLba;
        InvalidateRange(lba, (chunk + 511) / 512);
        // vvfat still needs individual writes after the mapping is published.
        for (UINT32 sector = 0; sector < fullSectors;) {
            UINT32 run = (volume->installerDisk || volume->store || volume->pages) ? fullSectors - sector : 1;
            if (!WriteFileSectors(lba + sector, run,
                                  src + bytesWritten + (size_t)sector * 512)) goto fail;
            sector += run;
        }
        bytesWritten += fullSectors * 512;
        UINT32 tail = chunk & 511;
        if (tail) {
            memset(gSectorBuf, 0, 512);
            memcpy(gSectorBuf, src + bytesWritten, tail);
            if (!WriteFileSectors(volume->PartStartLba + firstLba + fullSectors, 1,
                                   gSectorBuf)) goto fail;
            bytesWritten += tail;
        }
    }

    free(clusters);
    return TRUE;

fail:
    // Once published, the directory owns these clusters even on I/O error.
    if (!published) {
        if (linked) WriteFatEntry(clusters[firstNew - 1], current);
        for (UINT32 i = firstNew; i < count; i++) WriteFatEntry(clusters[i], 0);
    }
    free(clusters);
    return FALSE;
}
int FsHardLink(const char *src,const char *dst) {
    if (src[0]!=dst[0]) return EXDEV;
    if (!SelectVolume(src[0]-'A')) return EROFS;
    Efs *fs=PathFs(src+2);
    if (fs!=PathFs(dst+2)) return EXDEV;
    if (!fs) return ENOTSUP;
    FsDirEntry e;
    if (!EfsEntry(src+2,&e)) return ENOENT;
    if (e.IsDirectory || (UserUid() && UserUid()!=e.uid)) return EPERM;
    int rc=efs_link(fs,src+2,dst+2);
    switch (rc) {
    case EFS_OK: return 0;
    case EFS_EXISTS: return EEXIST;
    case EFS_READONLY: return EPERM;
    case EFS_FULL: return ENOSPC;
    case EFS_NAMETOOLONG: return ENAMETOOLONG;
    default: return EIO;
    }
}

int FsSetMtime(const FsDirEntry *entry,UINT64 seconds) {
    if (!SelectVolume(entry->Drive)) return EIO;
    Efs *fs=PathFs(entry->EfsPath);
    if (!fs) return ENOTSUP;
    if (UserUid() && UserUid()!=entry->uid) return EPERM;
    if (entry->flags&EFS_IMMUTABLE) return EPERM;
    return efs_set_mtime(fs,entry->EfsPath,seconds) ? EIO : 0;
}

BOOLEAN FsTouch(const FsDirEntry *entry) {
    if (!SelectVolume(entry->Drive)) return FALSE;
    Efs *fs = PathFs(entry->EfsPath);
    if (fs) return efs_touch(fs, entry->EfsPath) == EFS_OK;
    if (!entry->DirEntryLba || !gWriteSectors ||
        !gReadSectors(entry->DirEntryLba,1,gSectorBuf)) return FALSE;
    SetFatWriteTime((FatDirItem *)(gSectorBuf + entry->DirEntryOffset));
    return gWriteSectors(entry->DirEntryLba,1,gSectorBuf) && FsFlushWrites();
}

BOOLEAN FsDeletePath(const CHAR8 *Path) {
    if (FsIsCdPath((const char *)Path)) return FALSE;
    FsDirEntry entry;
    if (!FsFindPath(Path, &entry)) return FALSE;
    if (entry.IsCd) return FALSE;
    Efs *fs = PathFs(entry.EfsPath);
    if (fs == tmpfs && !strcasecmp(entry.EfsPath, "/tmp")) return FALSE;
    if (fs) return efs_remove(fs, entry.EfsPath) == EFS_OK;
    if (!entry.DirEntryLba) return FALSE;
    if (!gReadSectors(entry.DirEntryLba, 1, gSectorBuf)) return FALSE;
    gSectorBuf[entry.DirEntryOffset] = 0xE5;
    UINT8 attr = volume->vvfat && !volume->store ? entry.Attributes & ~1 : entry.Attributes;
    if (!WriteEntryAttributes(&entry, attr)) return FALSE;
    // Directory clusters must remain reachable until their entry is removed.
    if (entry.FirstCluster >= 2 && !IsEoc(entry.FirstCluster))
        FreeClusterChain(entry.FirstCluster);
    // A directory recreated immediately after rmdir can retain its mapping.
    // Never offer this hint to file data or directory extensions.
    if (entry.IsDirectory) volume->LastFreedDirectory = entry.FirstCluster;
    return FsFlushWrites();
}

BOOLEAN FsSetAttributes(const CHAR8 *Path, UINT8 mask, UINT8 value) {
    if (FsIsCdPath((const char *)Path)) return FALSE;
    FsDirEntry entry;
    if (!Path || !gReadSectors || !gWriteSectors ||
        !FsFindPath(Path, &entry) || entry.DirEntryLba == 0 || entry.IsDirectory) return FALSE;
    if (!gReadSectors(entry.DirEntryLba, 1, gSectorBuf)) return FALSE;
    // Only read-only, hidden, system, and archive are mutable.
    mask &= 0x27;
    return WriteEntryAttributes(&entry, (entry.Attributes & ~mask) | (value & mask));
}

BOOLEAN FsRenamePath(const CHAR8 *OldPath, const CHAR8 *NewPath) {
    if (FsPathDrive((const char *)OldPath) != FsPathDrive((const char *)NewPath)) return FALSE;
    if (FsIsCdPath((const char *)OldPath) || FsIsCdPath((const char *)NewPath)) return FALSE;
    char src[256], dst[256];
    if (!FsResolvePath((const char *)OldPath, src) ||
        !FsResolvePath((const char *)NewPath, dst) || !SelectVolume(src[0]-'A')) return FALSE;
    Efs *fs = PathFs(src+2);
    if (fs != PathFs(dst+2)) return FALSE;
    if (fs == tmpfs && (!strcasecmp(src+2,"/tmp") || !strcasecmp(dst+2,"/tmp"))) return FALSE;
    if (fs) return !efs_rename(fs, src+2, dst+2);
    FsDirEntry oldEntry;
    if (!FsFindPath(OldPath, &oldEntry) || oldEntry.DirEntryLba == 0) return FALSE;
    FsDirEntry existing;
    BOOLEAN targetExists = FsFindPath(NewPath, &existing);
    if (targetExists && existing.DirEntryLba == oldEntry.DirEntryLba &&
        existing.DirEntryOffset == oldEntry.DirEntryOffset) return TRUE;
    if (targetExists && existing.IsDirectory != oldEntry.IsDirectory) return FALSE;

    /* vvfat identifies a host-side rename by a deleted old entry and a new
       entry retaining the same first cluster. Windows setup can rename the
       same file more than once before QEMU commits its FAT view, which leaves
       that mapping in a state vvfat's commit assertion cannot accept. Give a
       file rename a fresh cluster chain so vvfat observes a normal create and
       delete pair. */
    if (!oldEntry.IsDirectory) {
        UINT32 oldParentCluster = 0, newParentCluster = 0;
        static CHAR8 oldLeaf[256], sameDirLeaf[256];
        if (ResolveParentAndName(OldPath, &oldParentCluster, oldLeaf) &&
            ResolveParentAndName(NewPath, &newParentCluster, sameDirLeaf) &&
            oldParentCluster == newParentCluster) {
            // For the common Setup case (TEMP.xxx -> final name in the same
            // directory), rename the existing dirent in place. Copying file
            // data to fresh clusters makes vvfat discard writes made before
            // the new mapping becomes visible, producing zero-filled files.
            if (targetExists && !FsDeletePath(NewPath)) return FALSE;
            if (!gReadSectors(oldEntry.DirEntryLba, 1, gSectorBuf)) return FALSE;
            FatDirItem *item = (FatDirItem *)(gSectorBuf + oldEntry.DirEntryOffset);
            Build83Name(sameDirLeaf, item->Name);
            if (!gWriteSectors(oldEntry.DirEntryLba, 1, gSectorBuf)) return FALSE;
            return FsFlushWrites();
        }

        FatDirItem savedItem;
        if (!gReadSectors(oldEntry.DirEntryLba, 1, gSectorBuf)) return FALSE;
        memcpy(&savedItem, gSectorBuf + oldEntry.DirEntryOffset, sizeof(savedItem));

        UINT32 size = oldEntry.FileSize;
        UINT8 *contents = (UINT8 *)HeapTryAlloc(size ? size : 1);
        if (!contents) return FALSE;
        UINT32 sourceBytes = size ? FsReadFile(&oldEntry, contents, size) : 0;
        if (size && sourceBytes != size) {
            free(contents);
            return FALSE;
        }
        FsSerialPrintf("FAT rename read: %.12s cluster=%u size=%u first=%02x %02x %02x %02x\n",
                       oldEntry.Name, oldEntry.FirstCluster, size,
                       size > 0 ? contents[0] : 0, size > 1 ? contents[1] : 0,
                       size > 2 ? contents[2] : 0, size > 3 ? contents[3] : 0);

        // Read the source before deleting a destination. Some FAT images may
        // temporarily alias entries during an earlier interrupted rename;
        // deleting the target first can free the source chain before it has
        // been copied to a fresh chain.
        if (!FsDeletePath(NewPath) && FsFindPath(NewPath, &existing)) {
            free(contents);
            return FALSE;
        }

        FsDirEntry newEntry;
        if (!FsCreatePath(NewPath, FALSE, &newEntry) ||
            !FsWriteFile(&newEntry, contents, size)) {
            free(contents);
            FsDeletePath(NewPath);
            return FALSE;
        }
        UINT8 verify[4] = {0};
        UINT32 verifyBytes = size ? FsReadFile(&newEntry, verify, sizeof(verify)) : 0;
        FsSerialPrintf("FAT rename verify: %.12s bytes=%u first=%02x %02x %02x %02x\n",
                       newEntry.Name, verifyBytes,
                       verify[0], verify[1], verify[2], verify[3]);
        free(contents);

        UINT32 parentCluster;
        static CHAR8 leaf[256];
        if (!ResolveParentAndName(NewPath, &parentCluster, leaf) ||
            !gReadSectors(newEntry.DirEntryLba, 1, gSectorBuf)) {
            FsDeletePath(NewPath);
            return FALSE;
        }
        (void)parentCluster;
        FatDirItem *newItem = (FatDirItem *)(gSectorBuf + newEntry.DirEntryOffset);
        Build83Name(leaf, savedItem.Name);
        savedItem.FirstClusterHi = (UINT16)(newEntry.FirstCluster >> 16);
        savedItem.FirstClusterLo = (UINT16)(newEntry.FirstCluster & 0xFFFF);
        savedItem.FileSize = size;
        memcpy(newItem, &savedItem, sizeof(savedItem));
        if (!WriteEntryAttributes(&newEntry, oldEntry.Attributes)) {
            FsDeletePath(NewPath);
            return FALSE;
        }
        if (!FsFlushWrites()) return FALSE;
        if (!FsDeletePath(OldPath)) {
            FsDeletePath(NewPath);
            return FALSE;
        }
        if (!FsFlushWrites()) return FALSE;
        return TRUE;
    }

    FsDeletePath(NewPath);
    UINT32 newParentCluster = 0;
    static CHAR8 newLeaf[256];
    if (!ResolveParentAndName(NewPath, &newParentCluster, newLeaf)) return FALSE;
    UINT64 newLba = 0;
    UINT32 newOff = 0;
    if (!AllocDirSlot(newParentCluster, &newLba, &newOff)) return FALSE;
    if (!gReadSectors(newLba, 1, gSectorBuf)) return FALSE;
    FatDirItem *item = (FatDirItem *)(gSectorBuf + newOff);
    memset(item, 0, sizeof(FatDirItem));
    Build83Name(newLeaf, item->Name);
    item->Attr           = oldEntry.Attributes;
    item->FirstClusterHi = (UINT16)(oldEntry.FirstCluster >> 16);
    item->FirstClusterLo = (UINT16)(oldEntry.FirstCluster & 0xFFFF);
    item->FileSize       = oldEntry.FileSize;
    if (!gWriteSectors(newLba, 1, gSectorBuf)) return FALSE;
    if (!gReadSectors(oldEntry.DirEntryLba, 1, gSectorBuf)) return FALSE;
    gSectorBuf[oldEntry.DirEntryOffset] = 0xE5;
    return gWriteSectors(oldEntry.DirEntryLba, 1, gSectorBuf);
}

// All native path checks use the same canonical drive path as the backend.
// Test search permission on every directory, including the volume root.
static int allowed(const FsDirEntry *entry,unsigned need) {
    if ((need&2) && (entry->flags&EFS_IMMUTABLE)) return EPERM;
    if (!UserUid()) return 0;
    unsigned shift=UserUid()==entry->uid ? 6 : UserGid()==entry->gid ? 3 : 0;
    return ((entry->permissions>>shift)&need)==need ? 0 : EACCES;
}

int FsAccess(const char *path,unsigned need,unsigned options) {
#ifdef EDOS_FUSE
    extern int FusePath(const char *);
    if (FusePath(path)) return EBUSY;
#endif
    char full[256];
    if (!FsResolvePath(path,full)) return ENOENT;
    BOOLEAN temporary = FsTmpPath(full[0]-'A',full+2);
    if (temporary && !full[6] && (options & ACCESS_PARENT)) return EBUSY;
    if (!temporary && !FsIsEfs(full[0]-'A'))
        return UserUid() && ((need&2) || options) ? EACCES : 0;
    if (!SelectVolume(full[0]-'A')) return ENOENT;
    FsDirEntry dir,entry;
    if (volume->efs) {
        if (!EfsEntry("/",&dir)) return EIO;
    } else {
        memset(&dir,0,sizeof dir);
        dir.permissions=0755;
    }
    if (!full[3]) return options&ACCESS_PARENT ? EPERM : allowed(&dir,need);
    char *part=full+3;
    for (;;) {
        int rc=allowed(&dir,1);
        if (rc) return rc;
        char *end=strchr(part,'/');
        if (end) *end=0;
        char target[16];
        if (part == full+3 && FsRootLink(full,target)) {
            if (!EfsEntry("/usr",&entry)) return ENOENT;
            if ((rc=allowed(&entry,1))) return rc;
        }
        int found=EfsEntry(full+2,&entry);
        if (!end) {
            if ((options&ACCESS_PARENT) || (!found && (options&ACCESS_CREATE))) {
                if (found && (entry.flags&EFS_IMMUTABLE)) return EPERM;
                // Sticky directory semantics for the shared temporary directory.
                if (found && temporary && !strcasecmp(dir.EfsPath,"/tmp") &&
                    UserUid() && UserUid()!=dir.uid && UserUid()!=entry.uid) return EPERM;
                return allowed(&dir,3);
            }
            return found ? allowed(&entry,need) : ENOENT;
        }
        if (!found) return ENOENT;
        if (!entry.IsDirectory) return ENOTDIR;
        dir=entry;
        *end='/';
        part=end+1;
    }
}

int FsSetOwnerMode(const char *path,int owner,int group,int mode) {
    int rc=FsAccess(path,0,0);
    if (rc) return rc;
    FsDirEntry e;
    if (!FsFindPath((CHAR8 *)path,&e)) return ENOENT;
    if (!e.EfsPath[0]) return ENOTSUP;
    if (UserUid() && (mode<0 || UserUid()!=e.uid)) return EPERM;
    if (e.flags&EFS_IMMUTABLE) return EPERM;
    if (owner<0) owner=e.uid;
    if (group<0) group=e.gid;
    if (mode<0) mode=e.permissions;
    return efs_setattr(PathFs(e.EfsPath),e.EfsPath,owner,group,mode) ? EIO : 0;
}

// A read error must never turn an authenticated console into a root shell.
int FsLoginRequired(void) {
    EfsInode db;
    return volumes[0].efs && (efs_stat(volumes[0].efs,"/etc/passwd",&db)!=EFS_NOTFOUND ||
        efs_stat(volumes[0].efs,"/etc/shadow",&db)!=EFS_NOTFOUND);
}

// Provision homes without temporarily changing the caller's credentials.
int FsEnsureHome(const char *path,unsigned uid,unsigned gid) {
    Efs *fs=volumes[0].efs;
    if (!fs) return EROFS;
    EfsInode inode;
    const char *dirs[]={"/home",path};
    for (unsigned i=0;i<2;i++) {
        unsigned owner=i ? uid : 0;
        int rc=efs_stat(fs,dirs[i],&inode);
        if (rc==EFS_NOTFOUND) {
            if (efs_create_as(fs,dirs[i],EFS_DIR,owner,i ? gid : 0,i ? 0700 : 0755))
                return ENOSPC;
        } else if (rc || inode.mode!=EFS_DIR || inode.uid!=owner ||
                   !(inode.flags&EFS_PERMISSIONS) || (inode.permissions & (i ? 0077 : 0022)))
            return EACCES;
    }
    return 0;
}

// The account service writes only these fixed, protected EFS paths.
void FsRecordSudoLecture(void) {
    Efs *fs=volumes[0].efs;
    if (!fs) return;
    char path[64];
    snprintf(path,sizeof path,"/etc/.sudo-lectured-%u",(unsigned)UserUid());
    // The caller has authenticated but still runs with its original UID.
    (void)efs_create_as(fs,path,EFS_FILE,0,0,0600);
}

int FsPublishAccounts(int secret,const char *data,size_t len) {
    Efs *fs=volumes[0].efs;
    const char *tmp=secret?"/etc/shadow.new":"/etc/passwd.new";
    const char *target=secret?"/etc/shadow":"/etc/passwd";
    int rc=efs_remove(fs,tmp);
    if (rc && rc!=EFS_NOTFOUND) return EIO;
    if (efs_create_as(fs,tmp,EFS_FILE,0,0,secret?0600:0644)) return EIO;
    if (efs_write(fs,tmp,0,data,len) || efs_rename(fs,tmp,target)) {
        efs_remove(fs,tmp);
        return EIO;
    }
    return 0;
}

// Called only by the cooperative I/O worker, outside disk transfers.
void FsDiskAttached(unsigned disk) {
    DiskVolume *saved=volume;
    ScanDisk(disk);
    volume=saved;
}

void FsDiskDetached(unsigned disk) {
#ifdef EDOS_NTFS
    ntfsDetach(disk);
#endif
    if ((int)disk==systemDisk) systemDisk=-2;
    // Drop pending writes to removed media, preserving FIFO order elsewhere.
    unsigned kept=0;
    for (unsigned i=0;i<gWriteCount;i++) {
        unsigned src=(gWriteHead+i)%FAT_WRITE_BUFFER_SECTORS;
        if (writeDisks[src]==disk) continue;
        unsigned dst=(gWriteHead+kept++)%FAT_WRITE_BUFFER_SECTORS;
        if (src==dst) continue;
        writeDisks[dst]=writeDisks[src];
        gWriteLbas[dst]=gWriteLbas[src];
        memcpy(gWriteData[dst],gWriteData[src],512);
    }
    gWriteCount=kept;
    for (unsigned i=0;i<volumeCount;i++) {
        DiskVolume *v=volumes+i;
        if (v->offline || v->disk!=disk) continue;
        FsDisconnectFiles(i+2);
        if (v->efs) efs_unmount(v->efs);
        *v=(DiskVolume){.disk=UINT32_MAX,.offline=TRUE};
        FsSerialPrintf("USB: unmounted %c:\n",'C'+i);
    }
    while (volumeCount>1 && volumes[volumeCount-1].offline) volumeCount--;
}
