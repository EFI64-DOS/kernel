#ifndef FS_H
#define FS_H

#include <efi/efi.h>
#include <stddef.h>

void FsSerialPrintf(const char *format, ...);

typedef enum _FatType {
    FAT_TYPE_NONE = 0,
    FAT_TYPE_FAT12,
    FAT_TYPE_FAT16,
    FAT_TYPE_FAT32
} FatType;

typedef BOOLEAN (*FsBlockReadFn)(UINT64 Lba, UINT32 SectorCount, VOID *Buffer);
typedef BOOLEAN (*FsBlockWriteFn)(UINT64 Lba, UINT32 SectorCount, const VOID *Buffer);

typedef struct _FsDirEntry {
    CHAR8   Name[13];       // 8.3 short name (e.g., "NCINST~1.EXE")
    CHAR8   LongName[256];  // Full VFAT Long File Name (or copy of Name if none)
    UINT8   Attributes;     // 0x10 = Directory, 0x20 = Archive
    UINT32  FirstCluster;   // FAT cluster or ISO extent block
    UINT32  FileSize;       // Size in bytes, including ISO directory extent sizes
    UINT16  WriteTime;      // FAT packed write time
    UINT16  WriteDate;      // FAT packed write date
    BOOLEAN IsDirectory;
    BOOLEAN IsCd;
    UINT32 uid, gid;
    UINT16 permissions, flags;
    UINT32 EfsInodeNumber, EfsLinks;
    UINT64 EfsModified, EfsCreated;
    char EfsPath[256]; // Volume-relative path for EFS file and directory operations
    UINT8 Drive; // DOS drive index, C = 2
    UINT64  DirEntryLba;    // Physical LBA of the 32-byte 8.3 directory entry
    UINT32  DirEntryOffset; // Byte offset (0..480) within DirEntryLba
} FsDirEntry;

BOOLEAN FsMount(BOOLEAN cdBoot, UINT32 volumeId, const void *media, UINT32 count);
struct Efs *FsSystemEfs(void);
int FsFatPartition(unsigned disk, UINT32 start, UINT32 sectors);
int FsSystemDisk(void); // -1 for CD, -2 when the source could not be identified
BOOLEAN FsReadEsp(UINT32 sector, UINT32 count, VOID *buffer);
unsigned FsFatCount(void); // Fixed disk volume count, including EFS (DOS CD offset)
int FsRootLink(const char *full, char target[16]);
BOOLEAN FsIsEfs(unsigned drive);
BOOLEAN FsTmpPath(unsigned drive, const char *normalizedPath);
unsigned FsDriveCount(void);
BOOLEAN FsPresent(unsigned drive);
void FsDiskAttached(unsigned disk);
void FsDiskDetached(unsigned disk);
void FsDisconnectFiles(unsigned drive);
int FsPathDrive(const char *path);
BOOLEAN FsSelectFat(unsigned drive);
typedef struct {
    UINT32 sectors, clusters, reserved, fats, fatSize, rootEntries, dataStart;
} FsGeometry;
BOOLEAN FsGetGeometry(unsigned drive, FsGeometry *geometry);
BOOLEAN FsReadVolumeSectors(UINT32 sector, UINT32 count, VOID *buffer);
unsigned FsBiosDiskCount(void);
BOOLEAN FsBiosGeometry(unsigned index, UINT32 *heads, UINT32 *track, UINT64 *size);
unsigned FsOsrDrive(void);
BOOLEAN FsPrepareWindows(unsigned drive);
BOOLEAN FsFinishWindows(void);
BOOLEAN FsWriteStartupSectors(UINT64 lba, UINT32 count, const VOID *data);
BOOLEAN FsBiosRead(unsigned index, UINT64 lba, UINT32 count, VOID *data);
BOOLEAN FsGetVolumeLabel(CHAR8 label[12]);
UINT64 FsBlocks(const FsDirEntry *entry);
BOOLEAN FsVolumeSpace(unsigned drive, UINT32 *sectors, UINT32 *total, UINT32 *available);
BOOLEAN FsGetSpace(unsigned drive, UINT32 *sectorsPerCluster, UINT32 *total, UINT32 *available);
BOOLEAN FsResolvePath(const char *path, char out[256]);
BOOLEAN FsIsCdPath(const char *path);
UINT32  FsListDir(const FsDirEntry *dir, FsDirEntry *OutEntries, UINT32 MaxEntries);
BOOLEAN FsFindPath(const CHAR8 *Path, FsDirEntry *OutEntry);
UINT32  FsReadFile(const FsDirEntry *Entry, VOID *Buffer, UINT32 MaxBytes);

// Physical FAT write operations
enum { ACCESS_PARENT=1, ACCESS_CREATE=2 };
int FsLoginRequired(void);
int FsEnsureHome(const char *path,unsigned uid,unsigned gid);
void FsRecordSudoLecture(void);
int FsPublishAccounts(int secret,const char *data,size_t len);
int FsAccess(const char *path,unsigned need,unsigned options);
int FsSetOwnerMode(const char *path,int owner,int group,int mode);
BOOLEAN FsCreateMode(const CHAR8 *path, BOOLEAN directory, FsDirEntry *out,unsigned mode);
BOOLEAN FsCreatePath(const CHAR8 *Path, BOOLEAN IsDirectory, FsDirEntry *OutEntry);
BOOLEAN FsWriteFile(FsDirEntry *Entry, const VOID *Buffer, UINT32 Size);
int FsHardLink(const char *src,const char *dst);
int FsSetMtime(const FsDirEntry *entry,UINT64 seconds);
BOOLEAN FsTouch(const FsDirEntry *entry);
BOOLEAN FsDeletePath(const CHAR8 *Path);
BOOLEAN FsRenamePath(const CHAR8 *OldPath, const CHAR8 *NewPath);
BOOLEAN FsSetAttributes(const CHAR8 *Path, UINT8 mask, UINT8 value);
// Flush pending sector writes to the backing disk.
BOOLEAN FsFlushWrites(VOID);

#endif // FS_H
