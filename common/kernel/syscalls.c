#include <asm/context.h>
#include <asm/cpu.h>
#include "proc.h"
#include "user_fd.h"
#include "dev.h"
#include <strings.h>
#include "iso9660.h"
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/times.h>
#include <sys/time.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/signal.h>

#include "bootinfo.h"
#include "heap.h"
#include "user.h"
#include "font.h"
#include "emu2.h"
#include "jit.h"
#include "fs.h"
#include "installer.h"
#include "ip_stack.h"
#include "keyboard.h"
#include "os_api.h"
#include "thread.h"

int _fltused = 1;

char *__env[1] = { 0 };
char **environ = __env;

static uint8_t *gHeapStart = 0;
static uint8_t *gHeapEnd   = 0;
static uint8_t *gHeapCurr  = 0;
static BOOLEAN gStdinNonBlock = FALSE;
#include "thread.h"
#include "tty.h"

typedef struct { char dirs[26][256]; int drive; } WorkingDirs;
static WorkingDirs working[MAX_THREADS] = {{.dirs={[2]="/"},.drive=2}};
static unsigned dirIndex[MAX_THREADS], dirRefs[MAX_THREADS]={1};
#define driveDirs (working[dirIndex[ThreadCurrentId()]].dirs)
#define currentDrive (working[dirIndex[ThreadCurrentId()]].drive)
const char *FsThreadCwd(int id) {
    WorkingDirs *w=&working[dirIndex[id]];
    return w->dirs[w->drive];
}
void FsThreadDrop(int id) { --dirRefs[dirIndex[id]]; }
void FsThreadShare(int id) {
    FsThreadDrop(id);
    dirIndex[id]=dirIndex[ThreadCurrentId()];
    ++dirRefs[dirIndex[id]];
}

void FsThreadInit(int dest,int source) {
    unsigned idx=0;
    while (idx<MAX_THREADS && dirRefs[idx]) idx++;
    if (idx==MAX_THREADS) __builtin_trap();
    dirIndex[dest]=idx;
    dirRefs[idx]=1;
    if (source >= 0) working[idx] = working[dirIndex[source]];
    else working[idx] = (WorkingDirs){.dirs={[2]="/"},.drive=2};
}
#define gCwd driveDirs[currentDrive]

static int baseDrive(const char *path) {
    if (!path) return -1;
    if (*path && path[1] == ':') {
        char d = path[0];
        if (d >= 'a' && d <= 'z') d -= 'a' - 'A';
        return d >= 'C' && d <= 'Z' ? d - 'A' : -1;
    }
    // Absolute Unix paths are the emulator's C mount. DOS backslashes
    // start at the root of the selected drive.
    return *path == '/' ? 2 : currentDrive;
}

BOOLEAN FsIsCdPath(const char *path) {
    return IsoBlocks() && FsPathDrive(path) == (int)FsFatCount() + 2;
}

// Normalize once, without permitting .. to escape a drive root.
static BOOLEAN normalizePath(const char *path, char out[256]) {
    int drive = baseDrive(path);
    if (!FsPresent(drive)) return FALSE;
    if (*path && path[1] == ':') path += 2;
    out[0] = 'A' + drive;
    out[1] = ':';
    out[2] = '/';
    size_t len = 3;
    if (*path != '/' && *path != '\\' && driveDirs[drive][0]) {
        const char *cwd = driveDirs[drive] + (drive == 2 ? 1 : 3);
        len += strlen(cwd);
        memcpy(out + 3, cwd, len - 3);
    }
    while (*path) {
        while (*path == '/' || *path == '\\') ++path;
        if (len > 3 && len <= 10) {
            char target[16];
            out[len] = 0;
            int size = FsRootLink(out,target);
            if (size) {
                memcpy(out+3,target,size);
                len = 3+size;
            }
        }
        const char *part = path;
        while (*path && *path != '/' && *path != '\\') ++path;
        size_t n = path - part;
        if (!n || (n == 1 && *part == '.')) continue;
        if (n == 2 && part[0] == '.' && part[1] == '.') {
            while (len > 3 && out[len-1] != '/') --len;
            if (len > 3) --len;
            continue;
        }
        if (len + (len > 3) + n >= 256) return FALSE;
        if (len > 3) out[len++] = '/';
        memcpy(out + len, part, n);
        len += n;
    }
    out[len] = 0;
    return TRUE;
}
// Keep the logical /mnt/D spelling for shell cwd and .. traversal. Only
// translate at the volume boundary so all backends see the same DOS path.
BOOLEAN FsResolvePath(const char *path,char out[256]) {
    if (!normalizePath(path,out)) return FALSE;
    if (strncasecmp(out,"C:/mnt/",7)) return TRUE;
    char letter=out[7];
    if (letter>='a' && letter<='z') letter-='a'-'A';
    if (letter<'D' || letter>'Z' || !FsPresent(letter-'A') ||
        (out[8] && out[8]!='/')) return FALSE;
    out[0]=letter;
    if (!out[8]) out[3]=0;
    else memmove(out+2,out+8,strlen(out+8)+1);
    return TRUE;
}

int FsPathDrive(const char *path) {
    char full[256];
    return FsResolvePath(path,full) ? full[0]-'A' : -1;
}

volatile BOOLEAN    gInEmu2       = FALSE;

typedef struct AllocHeader {
    size_t Size;
    size_t Magic;
    struct AllocHeader *NextFree;
    size_t reserved; // The MS x64 layout must also preserve alignment after hdr+1.
} AllocHeader;
_Static_assert(sizeof(AllocHeader)%16==0,"heap alignment");

#define ALLOC_MAGIC      0x48454150424C4B21ULL // "HEAPBLK!"
#define FREE_BLOCK_MAGIC 0x46524545424C4B21ULL // "FREEBLK!"

extern int dos_change_cwd(char *path);
extern void dos_set_default_drive(int drive);

static AllocHeader *gFreeList = NULL;
extern void KernelMemoryAllocationFailure(size_t requested);

void HeapInit(const BootInfo *Info) {
    if (!Info || Info->Magic != BOOTINFO_MAGIC || Info->HeapBase == 0 || Info->HeapSize <= 0x2000) {
        kprintf("[ERROR] Invalid BootInfo or HeapBase=0!\n");
        return;
    }
    gHeapStart = (uint8_t *)(uintptr_t)Info->HeapBase;
    gHeapEnd   = gHeapStart + Info->HeapSize - 0x1000;
    gHeapCurr  = gHeapStart;
}

void HeapUsage(size_t *total,size_t *available) {
    *total=gHeapEnd-gHeapStart;
    *available=gHeapEnd-gHeapCurr;
    for (AllocHeader *block=gFreeList;block;block=block->NextFree)
        *available+=block->Size;
}

void *sbrk(ptrdiff_t incr) {
    if (!gHeapCurr) {
        errno = ENOMEM;
        return (void *)-1;
    }
    uintptr_t aligned = ((uintptr_t)gHeapCurr + 15) & ~(uintptr_t)15;
    uint8_t *prevBreak = (uint8_t *)aligned;
    // Keep bump space for cleanup and kernel work. The normal free list
    // can still satisfy requests even when this boundary has been reached.
    uint8_t *limit=gHeapEnd;
    if (UserAllocating() && incr>0) {
        size_t reserve=(size_t)(gHeapEnd-gHeapStart)/16;
        if (reserve>(2u<<20)) reserve=2u<<20;
        limit-=reserve;
    }
    if (prevBreak > limit || incr < 0 || (uintptr_t)incr > (uintptr_t)(limit - prevBreak)) {
        errno = ENOMEM;
        return (void *)-1;
    }
    gHeapCurr = prevBreak + incr;
    return prevBreak;
}

void *_sbrk(ptrdiff_t incr) { return sbrk(incr); }

static void *allocateBlock(size_t size) {
    if (size == 0) size = 16;
    if (size > SIZE_MAX - 15) {
        errno = ENOMEM;
        return NULL;
    }
    size = (size + 15) & ~(size_t)15;

    // Keep large reusable image and stack blocks available when allocating
    // small objects such as page tables between process invocations.
    AllocHeader **best = NULL;
    for (AllocHeader **link = &gFreeList; *link; link = &(*link)->NextFree) {
        AllocHeader *candidate = *link;
        if (candidate->Magic == FREE_BLOCK_MAGIC && candidate->Size >= size &&
            (!best || candidate->Size < (*best)->Size)) {
            best = link;
            if (candidate->Size == size) break;
        }
    }
    if (best) {
        AllocHeader *hdr = *best;
        // Do not consume a recovered multi-megabyte arena for a small fd.
        if (hdr->Size-size >= sizeof(AllocHeader)+16) {
            AllocHeader *tail=(AllocHeader *)((uint8_t *)(hdr+1)+size);
            *tail=(AllocHeader){hdr->Size-size-sizeof(*tail),FREE_BLOCK_MAGIC,hdr->NextFree};
            *best=tail;
            hdr->Size=size;
        } else {
            *best=hdr->NextFree;
        }
        hdr->Magic = ALLOC_MAGIC;
        hdr->NextFree = NULL;
        return hdr+1;
    }

    // Grow the heap when no reusable block fits.
    if (size > SIZE_MAX - sizeof(AllocHeader)) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = sizeof(AllocHeader) + size;
    AllocHeader *hdr = (AllocHeader *)sbrk((ptrdiff_t)total);
    if (hdr == (AllocHeader *)-1 || !hdr) {
        errno = ENOMEM;
        return NULL;
    }
    hdr->Size     = size;
    hdr->Magic    = ALLOC_MAGIC;
    hdr->NextFree = NULL;
    return (void *)(hdr + 1);
}

void *HeapTryAlloc(size_t size) {
    void *result=allocateBlock(size);
    if (!result) UserAllocationFailed(size);
    return result;
}

void *malloc(size_t size) {
    void *result = HeapTryAlloc(size);
    if (!result && !UserAllocating()) KernelMemoryAllocationFailure(size);
    return result;
}

void free(void *ptr) {
    if (!ptr) return;
    AllocHeader *hdr = ((AllocHeader *)ptr) - 1;
    if (hdr->Magic != ALLOC_MAGIC) return;

    // Address order lets us join both neighbours without extra metadata.
    // This matters when an entire process tree releases interleaved pages.
    AllocHeader **link = &gFreeList, **before = NULL;
    while (*link && (uintptr_t)*link < (uintptr_t)hdr) {
        before = link;
        link = &(*link)->NextFree;
    }
    hdr->Magic = FREE_BLOCK_MAGIC;
    hdr->NextFree = *link;
    *link = hdr;
    if (before && (uint8_t *)(*before + 1) + (*before)->Size == (uint8_t *)hdr) {
        (*before)->Size += sizeof(*hdr) + hdr->Size;
        (*before)->NextFree = hdr->NextFree;
        link = before;
        hdr = *link;
    }
    AllocHeader *next = hdr->NextFree;
    if (next && (uint8_t *)(hdr + 1) + hdr->Size == (uint8_t *)next) {
        hdr->Size += sizeof(*next) + next->Size;
        hdr->NextFree = next->NextFree;
    }
    if ((uint8_t *)(hdr + 1) + hdr->Size == gHeapCurr) {
        *link = NULL;
        gHeapCurr = (uint8_t *)hdr;
    }
}

void *calloc(size_t nmemb, size_t size) {
    if (size && nmemb > SIZE_MAX / size) {
        if (UserAllocating()) UserAllocationFailed(SIZE_MAX);
        else KernelMemoryAllocationFailure(SIZE_MAX);
        errno = ENOMEM;
        return NULL;
    }
    size_t total = nmemb * size;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

static void *resizeBlock(void *ptr, size_t size, void *(*allocate)(size_t)) {
    if (size>SIZE_MAX-15) { errno=ENOMEM; return NULL; }
    if (!ptr) return allocate(size);
    if (size == 0) { free(ptr); return NULL; }

    AllocHeader *hdr = ((AllocHeader *)ptr) - 1;
    if (hdr->Magic == ALLOC_MAGIC) {
        if (hdr->Size >= size) {
            return ptr;
        }
        // Extend in-place if block is at the top of gHeapCurr!
        uint8_t *blockEnd = (uint8_t *)(hdr + 1) + hdr->Size;
        size_t alignedNew = (size + 15) & ~(size_t)15;
        if (blockEnd == gHeapCurr) {
            size_t extra = alignedNew - hdr->Size;
            if (sbrk((ptrdiff_t)extra) != (void *)-1) {
                hdr->Size = alignedNew;
                return ptr;
            }
        }
    }

    void *newPtr = allocate(size);
    if (newPtr && hdr->Magic == ALLOC_MAGIC) {
        size_t copySz = (hdr->Size < size) ? hdr->Size : size;
        memcpy(newPtr, ptr, copySz);
        free(ptr);
    }
    return newPtr;
}

void *realloc(void *ptr, size_t size) {
    return resizeBlock(ptr,size,malloc);
}

void *HeapTryRealloc(void *ptr, size_t size) {
    return resizeBlock(ptr,size,HeapTryAlloc);
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

int memcmp(const void *s1, const void *s2, size_t n) {
    const uint8_t *p1 = (const uint8_t *)s1;
    const uint8_t *p2 = (const uint8_t *)s2;
    while (n--) {
        if (*p1 != *p2) {
            return (int)*p1 - (int)*p2;
        }
        p1++;
        p2++;
    }
    return 0;
}


// ==========================================
// 2. File Descriptor Table (fd 3 .. OS_FD_LIMIT-1)
// ==========================================
#define MAX_OPEN_FILES OS_FD_LIMIT
#define FIRST_FILE_FD  3
#define MAX_RAM_FILES 512

typedef struct {
    BOOLEAN    InUse;
    unsigned   lockMode;
    BOOLEAN    Disconnected;
    BOOLEAN    Writable;
    BOOLEAN    Dirty;
    int        RamIndex;  // >= 0 if backed by gRamFiles, -1 if backed by FAT
    FsDirEntry Entry;
    UINT8     *DataCache; // Cached file bytes so lseek/partial read works cleanly
    UINT32     Size;
    UINT32     Capacity;
    UINT32     Offset;
} OpenFileSlot;

static time_t FatEntryWriteTime(const FsDirEntry *entry) {
    unsigned month = (entry->WriteDate >> 5) & 0x0F;
    unsigned day = entry->WriteDate & 0x1F;
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;

    struct tm value;
    memset(&value, 0, sizeof(value));
    value.tm_year = 80 + ((entry->WriteDate >> 9) & 0x7F);
    value.tm_mon = (int)month - 1;
    value.tm_mday = (int)day;
    value.tm_hour = (entry->WriteTime >> 11) & 0x1F;
    value.tm_min = (entry->WriteTime >> 5) & 0x3F;
    value.tm_sec = (entry->WriteTime & 0x1F) * 2;
    value.tm_isdst = -1;
    time_t result = mktime(&value);
    return result == (time_t)-1 ? 0 : result;
}

typedef struct {
    BOOLEAN InUse;
    BOOLEAN IsDirectory;
    char    Path[256];
    UINT8  *Data;
    UINT32  Size;
    UINT32  Capacity;
} RamFileEntry;

static RamFileEntry gRamFiles[MAX_RAM_FILES];
static OpenFileSlot gOpenFiles[MAX_OPEN_FILES];

static void NormalizeOverlayPath(const char *in, char *out, size_t outSize) {
    size_t j = 0;
    if (!in || !in[0]) {
        out[0] = '\0';
        return;
    }
    if (in[0] != '/' && in[0] != '\\' && j + 1 < outSize) {
        out[j++] = '/';
    }
    for (size_t i = 0; in[i] && j + 1 < outSize; i++) {
        char c = in[i];
        if (c == '\\') c = '/';
        // Case-insensitive uppercase normalization (FAT/DOS style)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c == '/' && j > 0 && out[j - 1] == '/') continue;
        out[j++] = c;
    }
    while (j > 1 && out[j - 1] == '/') j--;
    out[j] = '\0';
}

static RamFileEntry *FindRamFile(const char *path) {
    char norm[256];
    NormalizeOverlayPath(path, norm, sizeof(norm));
    for (int i = 0; i < MAX_RAM_FILES; i++) {
        if (gRamFiles[i].InUse && strcmp(gRamFiles[i].Path, norm) == 0) {
            return &gRamFiles[i];
        }
    }
    return NULL;
}

static RamFileEntry *CreateRamFile(const char *path, BOOLEAN isDir) {
    RamFileEntry *existing = FindRamFile(path);
    if (existing) {
        if (!isDir && existing->Data) {
            free(existing->Data);
            existing->Data = NULL;
        }
        existing->IsDirectory = isDir;
        existing->Size = 0;
        existing->Capacity = 0;
        return existing;
    }
    for (int i = 0; i < MAX_RAM_FILES; i++) {
        if (!gRamFiles[i].InUse) {
            memset(&gRamFiles[i], 0, sizeof(RamFileEntry));
            gRamFiles[i].InUse = TRUE;
            gRamFiles[i].IsDirectory = isDir;
            NormalizeOverlayPath(path, gRamFiles[i].Path, sizeof(gRamFiles[i].Path));
            return &gRamFiles[i];
        }
    }
    return NULL;
}

void FsDisconnectFiles(unsigned drive) {
    for (int i=FIRST_FILE_FD;i<MAX_OPEN_FILES;i++) {
        OpenFileSlot *slot=&gOpenFiles[i];
        if (slot->InUse && slot->RamIndex<0 && slot->Entry.Drive==drive)
            slot->Disconnected=TRUE;
    }
    for (unsigned i=0;i<MAX_THREADS;i++) {
        WorkingDirs *w=working+i;
        w->dirs[drive][0]=0;
        if (w->drive==(int)drive) w->drive=2;
        char *cwd=w->dirs[2];
        if (!strncasecmp(cwd,"/mnt/",5) && (cwd[5]&~32)=='A'+drive &&
            (!cwd[6] || cwd[6]=='/')) strcpy(cwd,"/");
    }
}

static OpenFileSlot *GetFileSlot(int fd) {
    if (fd < FIRST_FILE_FD || fd >= MAX_OPEN_FILES) return NULL;
    if (!gOpenFiles[fd].InUse || gOpenFiles[fd].Disconnected) return NULL;
    return &gOpenFiles[fd];
}

static int AllocFileSlot(void) {
    for (int i = FIRST_FILE_FD; i < MAX_OPEN_FILES; i++) {
        if (!gOpenFiles[i].InUse) {
            memset(&gOpenFiles[i], 0, sizeof(OpenFileSlot));
            gOpenFiles[i].RamIndex = -1;
            return i;
        }
    }
    return -1;
}

int open(const char *name, int flags, ...) {
    if (!name) {
        errno = EINVAL;
        return -1;
    }

    BOOLEAN wantWrite = ((flags & O_WRONLY) || (flags & O_RDWR) || (flags & O_CREAT) || (flags & O_TRUNC)) ? TRUE : FALSE;
    char full[256];
    // Native device opens are handled by FdCall. Never fall through to
    // disk for a kernel open in a virtual directory.
    if (DevLookup(name)) { errno=wantWrite ? EROFS : ENOENT; return -1; }
    if (ProcPath(name,full)) {
        if (wantWrite) { errno=EROFS; return -1; }
        char data[PROC_BUFSIZE];
        const char *source;
        int size=ProcRead(full,data,&source);
        if (size<0) return -1;
        int fd=AllocFileSlot();
        if (fd<0) { errno=EMFILE; return -1; }
        OpenFileSlot *slot=gOpenFiles+fd;
        int log=!strcasecmp(full,"C:/proc/kmsg");
        if (!log && source==data && size>=PROC_BUFSIZE) { errno=EOVERFLOW; return -1; }
        slot->DataCache=HeapTryAlloc(log ? 65537 : size+1);
        if (!slot->DataCache) { errno=ENOMEM; return -1; }
        if (log) size=KlogSnapshot((char *)slot->DataCache);
        else memcpy(slot->DataCache,source,size);
        slot->DataCache[size]=0;
        slot->Capacity=size+1;
        slot->Size=size;
        slot->InUse=TRUE;
        return fd;
    }
    if (wantWrite && FsIsCdPath(name)) { errno = EROFS; return -1; }
    if (wantWrite) {
        unsigned mode=0644;
        if (flags&O_CREAT) {
            va_list ap;
            va_start(ap,flags);
            mode=va_arg(ap,int)&0755;
            va_end(ap);
        }
        FsDirEntry entry;
        if (!FsFindPath((const CHAR8 *)name, &entry)) {
            if (!(flags & O_CREAT) || !FsCreateMode((const CHAR8 *)name,FALSE,&entry,mode)) {
                errno = (flags & O_CREAT) ? ENOSPC : ENOENT;
                return -1;
            }
        } else if (entry.IsDirectory) {
            errno = EISDIR;
            return -1;
        } else if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
            errno = EEXIST;
            return -1;
        } else if ((entry.Attributes & 0x01) != 0) {
            errno = EACCES;
            return -1;
        }

        int fd = AllocFileSlot();
        if (fd < 0) {
            errno = EMFILE;
            return -1;
        }
        gOpenFiles[fd].InUse    = TRUE;
        gOpenFiles[fd].Writable = TRUE;
        gOpenFiles[fd].RamIndex = -1;
        gOpenFiles[fd].Dirty = (flags & O_TRUNC) != 0;
        gOpenFiles[fd].Entry = entry;
        gOpenFiles[fd].Size = (flags & O_TRUNC) ? 0 : entry.FileSize;
        gOpenFiles[fd].Capacity = gOpenFiles[fd].Size;
        if (gOpenFiles[fd].Size) {
            gOpenFiles[fd].DataCache = malloc(gOpenFiles[fd].Size);
            if (!gOpenFiles[fd].DataCache || FsReadFile(&entry, gOpenFiles[fd].DataCache, gOpenFiles[fd].Size) != gOpenFiles[fd].Size) {
                free(gOpenFiles[fd].DataCache);
                memset(&gOpenFiles[fd], 0, sizeof(gOpenFiles[fd]));
                errno = ENOMEM;
                return -1;
            }
        }
        gOpenFiles[fd].Offset = (flags & O_APPEND) ? gOpenFiles[fd].Size : 0;
        // Keep the old FAT chain reachable until close(). Writes are cached
        // per handle and committed as one replacement chain there; publishing
        // a zero-length directory entry now can make vvfat commit stale
        // write offsets against a file whose recorded size is zero.
        return fd;
    }

    RamFileEntry *ram = FindRamFile(name);
    if (ram) {
        if (ram->IsDirectory) {
            errno = EISDIR;
            return -1;
        }
        int fd = AllocFileSlot();
        if (fd < 0) {
            errno = EMFILE;
            return -1;
        }
        gOpenFiles[fd].InUse    = TRUE;
        gOpenFiles[fd].Writable = FALSE;
        gOpenFiles[fd].RamIndex = (int)(ram - gRamFiles);
        gOpenFiles[fd].Size     = ram->Size;
        gOpenFiles[fd].Offset   = 0;
        return fd;
    }

    FsDirEntry entry;
    if (!FsFindPath((const CHAR8 *)name, &entry)) {
        errno = ENOENT;
        return -1;
    }

    if (strcmp((const char *)entry.Name, "WPVIEW.EXE") == 0) {
        FsSerialPrintf("FAT open WPVIEW.EXE: size=%u first=%u\n",
                       entry.FileSize, entry.FirstCluster);
    }

    if (entry.IsDirectory) {
        errno = EISDIR;
        return -1;
    }

    int fd = AllocFileSlot();
    if (fd < 0) {
        errno = EMFILE;
        return -1;
    }

    UINT8 *buf = NULL;
    if (!entry.IsCd && entry.FileSize > 0) {
        buf = (UINT8 *)HeapTryAlloc(entry.FileSize);
        if (!buf) {
            errno = ENOMEM;
            return -1;
        }
        UINT32 readBytes = FsReadFile(&entry, buf, entry.FileSize);
        if (readBytes != entry.FileSize) {
            free(buf);
            errno = EIO;
            return -1;
        }
    }

    gOpenFiles[fd].InUse     = TRUE;
    gOpenFiles[fd].Writable  = FALSE;
    gOpenFiles[fd].RamIndex  = -1;
    gOpenFiles[fd].Entry     = entry;
    gOpenFiles[fd].DataCache = buf;
    gOpenFiles[fd].Size      = entry.FileSize;
    gOpenFiles[fd].Capacity  = entry.FileSize;
    gOpenFiles[fd].Offset    = 0;
    return fd;
}

static int CommitOpenFile(int file) {
    OpenFileSlot *slot = GetFileSlot(file);
    if (!slot) {
        errno = EBADF;
        return -1;
    }

    // EFS writes use paths. Do not commit a stale buffer over a file
    // replaced by another owner while a descriptor was open.
    if (slot->Dirty && slot->Entry.EfsPath[0]) {
        FsDirEntry current;
        char path[260];
        snprintf(path,sizeof path,"%c:%s",'A'+slot->Entry.Drive,slot->Entry.EfsPath);
        if (!FsFindPath((CHAR8 *)path,&current) || current.uid!=slot->Entry.uid ||
            current.gid!=slot->Entry.gid || current.permissions!=slot->Entry.permissions) {
            errno=EACCES;
            return -1;
        }
    }
    if (slot->Dirty && slot->Writable && slot->RamIndex < 0 &&
        !FsWriteFile(&slot->Entry, slot->DataCache, slot->Size)) {
        errno = EIO;
        return -1;
    }

    slot->Dirty = FALSE;
    return 0;
}

int fsync(int file) {
    if (CommitOpenFile(file)) return -1;
    OpenFileSlot *slot = GetFileSlot(file);
    if (FsTmpPath(slot->Entry.Drive, slot->Entry.EfsPath)) return 0;
    if (FsFlushWrites()) return 0;
    errno = EIO;
    return -1;
}

static void ReleaseFileSlot(OpenFileSlot *slot) {
    if (slot->DataCache) {
        free(slot->DataCache);
        slot->DataCache = NULL;
    }
    slot->Disconnected=FALSE;
    slot->InUse    = FALSE;
    slot->Writable = FALSE;
    slot->RamIndex = -1;
    slot->Size     = 0;
    slot->Capacity = 0;
    slot->Offset   = 0;
}

static int disconnected(int file) {
    if (file<FIRST_FILE_FD || file>=MAX_OPEN_FILES || !gOpenFiles[file].Disconnected) return 0;
    ReleaseFileSlot(gOpenFiles+file);
    errno=EIO;
    return 1;
}

int close(int file) {
    if (disconnected(file)) return -1;
    if (CommitOpenFile(file)) return -1;
    ReleaseFileSlot(GetFileSlot(file));
    return 0;
}

// fclose consumes the stream even when write-back fails. Release its
// descriptor in both cases and report the error to the application's libc.
static int NativeClose(int file) {
    if (disconnected(file)) return -1;
    OpenFileSlot *slot = GetFileSlot(file);
    if (!slot) { errno = EBADF; return -1; }
    int result = slot->Writable ? fsync(file) : 0;
    ReleaseFileSlot(slot);
    return result;
}

_READ_WRITE_RETURN_TYPE read(int file, void *buf, size_t len) {
    char *ptr = (char *)buf;
    if (!ptr) {
        errno = EINVAL;
        return -1;
    }
    if (len == 0) return 0;

    if (file == 0) {
        if (gInEmu2 || InstallerActive) {
            if (InstallerActive) IpPoll();
            size_t count = 0;
            CHAR8 c = 0;
            while (count < len && KbdTryGetChar(&c)) {
                ptr[count++] = (char)c;
            }
            return (_READ_WRITE_RETURN_TYPE)count;
        }

        size_t count = 0;
        while (count < len) {
            CHAR8 c = KbdGetChar();
            if (c == '\b') {
                if (count > 0) {
                    count--;
                    PutChar('\b');
                }
                continue;
            }
            if (c == '\n' || c == '\r') {
                PutChar('\r');
                PutChar('\n');
                ptr[count++] = '\n';
                break;
            }
            PutChar(c);
            ptr[count++] = (char)c;
        }
        return (_READ_WRITE_RETURN_TYPE)count;
    }

    OpenFileSlot *slot = GetFileSlot(file);
    if (!slot) {
        errno = EBADF;
        return -1;
    }

    const UINT8 *src = (slot->RamIndex >= 0) ? gRamFiles[slot->RamIndex].Data : slot->DataCache;
    UINT32 totalSize = (slot->RamIndex >= 0) ? gRamFiles[slot->RamIndex].Size : slot->Size;

    if (slot->Offset >= totalSize) {
        return 0;
    }

    UINT32 avail  = totalSize - slot->Offset;
    UINT32 toCopy = (len < (size_t)avail) ? (UINT32)len : avail;
    if (slot->Entry.IsCd && toCopy) {
        toCopy = IsoRead(&slot->Entry, slot->Offset, ptr, toCopy);
        if (!toCopy) { errno = EIO; return -1; }
    } else if (toCopy > 0 && src) {
        memcpy(ptr, src + slot->Offset, toCopy);
    }
    slot->Offset += toCopy;
    return (_READ_WRITE_RETURN_TYPE)toCopy;
}

_READ_WRITE_RETURN_TYPE write(int file, const void *buf, size_t len) {
    const char *ptr = (const char *)buf;
    if (!ptr) {
        errno = EINVAL;
        return -1;
    }

    if (file == 1 || file == 2) {
        ConsoleWrite(ptr, len);
        return (_READ_WRITE_RETURN_TYPE)len;
    }

    OpenFileSlot *slot = GetFileSlot(file);
    if (!slot) {
        errno = EBADF;
        return -1;
    }
    if (!slot->Writable) {
        errno = EROFS;
        return -1;
    }
    if (len == 0) return 0;

    if (slot->RamIndex < 0) {
        if (len > UINT32_MAX) { errno = EFBIG; return -1; }
        if (len > UINT32_MAX - slot->Offset) { errno = EFBIG; return -1; }
        UINT32 endPos = slot->Offset + (UINT32)len;
        if (endPos > slot->Capacity) {
            UINT32 newCapacity = slot->Capacity ? slot->Capacity : 4096;
            while (newCapacity < endPos && newCapacity <= UINT32_MAX / 2) newCapacity *= 2;
            if (newCapacity < endPos) newCapacity = endPos;
            UINT8 *newData = realloc(slot->DataCache, newCapacity);
            if (!newData) { errno = ENOMEM; return -1; }
            slot->DataCache = newData;
            slot->Capacity = newCapacity;
        }
        if (slot->Offset > slot->Size) memset(slot->DataCache + slot->Size, 0, slot->Offset - slot->Size);
        slot->Dirty = TRUE;
        memcpy(slot->DataCache + slot->Offset, ptr, len);
        if (endPos > slot->Size) slot->Size = endPos;
        slot->Offset = endPos;
        return (_READ_WRITE_RETURN_TYPE)len;
    }

    RamFileEntry *ram = &gRamFiles[slot->RamIndex];
    if (len > UINT32_MAX - slot->Offset) { errno = EFBIG; return -1; }
    UINT32 endPos = slot->Offset + (UINT32)len;
    if (endPos > ram->Capacity) {
        UINT32 newCap = endPos < 16384 ? 16384 : endPos > UINT32_MAX/2 ? endPos : endPos*2;
        UINT8 *newBuf = (UINT8 *)realloc(ram->Data, newCap);
        if (!newBuf) {
            errno = ENOMEM;
            return -1;
        }
        if (newCap > ram->Capacity) {
            memset(newBuf + ram->Capacity, 0, newCap - ram->Capacity);
        }
        ram->Data     = newBuf;
        ram->Capacity = newCap;
    }

    memcpy(ram->Data + slot->Offset, ptr, len);
    slot->Offset = endPos;
    if (endPos > ram->Size) {
        ram->Size = endPos;
    }
    slot->Size = ram->Size;
    return (_READ_WRITE_RETURN_TYPE)len;
}

off_t lseek(int file, off_t ptr, int dir) {
    if (file >= 0 && file <= 2) return 0;

    OpenFileSlot *slot = GetFileSlot(file);
    if (!slot) {
        errno = EBADF;
        return -1;
    }

    UINT32 totalSize = (slot->RamIndex >= 0) ? gRamFiles[slot->RamIndex].Size : slot->Size;
    INT64 newPos = 0;
    if (dir == SEEK_SET) {
        newPos = (INT64)ptr;
    } else if (dir == SEEK_CUR) {
        newPos = (INT64)slot->Offset + (INT64)ptr;
    } else if (dir == SEEK_END) {
        newPos = (INT64)totalSize + (INT64)ptr;
    } else {
        errno = EINVAL;
        return -1;
    }

    if (newPos < 0) {
        errno = EINVAL;
        return -1;
    }

    if ((UINT64)newPos > UINT32_MAX || (off_t)newPos < 0) {
        errno = EOVERFLOW;
        return -1;
    }
    slot->Offset = (UINT32)newPos;
    return (off_t)slot->Offset;
}

int fstat(int file, struct stat *st) {
    if (!st) {
        errno = EINVAL;
        return -1;
    }
    memset(st, 0, sizeof(struct stat));

    if (file >= 0 && file <= 2) {
        st->st_mode = S_IFCHR;
        return 0;
    }

    OpenFileSlot *slot = GetFileSlot(file);
    if (!slot) {
        errno = EBADF;
        return -1;
    }

    UINT32 totalSize = (slot->RamIndex >= 0) ? gRamFiles[slot->RamIndex].Size : slot->Size;
    st->st_mode    = S_IFREG | (slot->Writable ? 0666 : 0444);
    if (slot->Entry.EfsPath[0]) {
        FsDirEntry e;
        char path[260];
        snprintf(path,sizeof path,"%c:%s",'A'+slot->Entry.Drive,slot->Entry.EfsPath);
        if (FsFindPath((CHAR8 *)path,&e)) {
            st->st_mode=S_IFREG|e.permissions;
            st->st_nlink=e.EfsLinks;
            st->st_mtime=e.EfsModified;
            memcpy(st->st_spare4,&e.EfsCreated,sizeof e.EfsCreated);
            st->st_ino=e.EfsInodeNumber;
            st->st_dev=FsTmpPath(e.Drive,e.EfsPath) ? OS_TMPFS_DEV : e.Drive;
            st->st_uid=e.uid;
            st->st_gid=e.gid;
        }
    }
    if (!st->st_nlink) st->st_nlink=1;
    st->st_size    = (off_t)totalSize;
    if (!slot->Entry.EfsPath[0]) st->st_mtime = (slot->RamIndex >= 0) ? 0 : FatEntryWriteTime(&slot->Entry);
    st->st_blksize = 512;
    st->st_blocks  = (totalSize + 511) / 512;
    return 0;
}

int stat(const char *file, struct stat *st) {
    if (!file || !st) {
        errno = EINVAL;
        return -1;
    }
    memset(st, 0, sizeof(struct stat));

    int node=DevLookup(file);
    if (node==DEV_PTS) {
        char full[256];
        if (!FsResolvePath(file,full) || !PtyLookup(full+11,st)) { errno=ENOENT; return -1; }
        return 0;
    }
    if (node) return DevStat(node,st);
    char proc[256];
    if (ProcPath(file,proc)) {
        char data[PROC_BUFSIZE];
        int size=ProcRead(proc,data,NULL);
        if (size<0 && errno!=EISDIR) return -1;
        unsigned uid,gid;
        if (ProcOwner(proc,&uid,&gid)) { st->st_uid=uid; st->st_gid=gid; }
        st->st_mode=size<0 ? S_IFDIR|0555 : S_IFREG|0444;
        st->st_nlink=1;
        // Process subdirectories must differ from /proc for cycle detection.
        if (size<0 && proc[7]) {
            unsigned pid=!strcasecmp(proc+8,"self") ? UserPid() : strtoul(proc+8,NULL,10);
            st->st_ino=1+pid%65535;
        }
        st->st_size=size<0 ? 0 : size;
        st->st_blksize=512;
        return 0;
    }
    // Root directory ("/", "\\", or "") is always a valid directory
    if (file[0] == '\0' || (!FsIsEfs(FsPathDrive(file)) && (!strcmp(file,"/") || !strcmp(file,"\\")))) {
        st->st_dev=FsPathDrive(file);
        st->st_mode    = S_IFDIR | 0755;
        st->st_size    = 0;
        st->st_blksize = 512;
        st->st_blocks  = 0;
        return 0;
    }

    FsDirEntry entry;
    if (!FsFindPath((const CHAR8 *)file, &entry)) {
        errno = ENOENT;
        return -1;
    }

    st->st_nlink = 1;
    st->st_ino = entry.EfsPath[0] ? entry.EfsInodeNumber : entry.FirstCluster;
    st->st_dev = FsTmpPath(entry.Drive, entry.EfsPath) ? OS_TMPFS_DEV : entry.Drive;
    st->st_mode = entry.IsDirectory ? (S_IFDIR | 0755) :
                  (S_IFREG | ((entry.Attributes & 0x01) ? 0444 : 0666));
    if (entry.EfsPath[0]) {
        st->st_mode=(entry.IsDirectory ? S_IFDIR : S_IFREG)|entry.permissions;
        st->st_nlink=entry.EfsLinks;
        memcpy(st->st_spare4,&entry.EfsCreated,sizeof entry.EfsCreated);
        st->st_uid=entry.uid;
        st->st_gid=entry.gid;
    }
    st->st_size    = entry.IsDirectory ? 0 : (off_t)entry.FileSize;
    st->st_mtime   = entry.EfsPath[0] ? (time_t)entry.EfsModified : FatEntryWriteTime(&entry);
    st->st_blksize = 512;
    st->st_blocks  = FsBlocks(&entry);
    return 0;
}

// Open descriptions survive dup/fork and release their lock on last close.
// EFS inode numbers are volume-local, including the separate tmpfs volume.
static int sameFile(const FsDirEntry *a,const FsDirEntry *b) {
    if (a->Drive!=b->Drive) return 0;
    if (a->EfsPath[0] || b->EfsPath[0])
        return a->EfsInodeNumber && a->EfsInodeNumber==b->EfsInodeNumber &&
            FsTmpPath(a->Drive,a->EfsPath)==FsTmpPath(b->Drive,b->EfsPath);
    return a->DirEntryLba && a->DirEntryLba==b->DirEntryLba &&
        a->DirEntryOffset==b->DirEntryOffset;
}

int NativeSameFile(int a,int b) {
    if (a<3 || b<3 || a>=MAX_OPEN_FILES || b>=MAX_OPEN_FILES) return 0;
    return sameFile(&gOpenFiles[a].Entry,&gOpenFiles[b].Entry);
}

int ftruncate(int fd,off_t length);
int NativeFileControl(int fd, unsigned op, uint64_t value) {
    OpenFileSlot *s=GetFileSlot(fd);
    if (!s) return EBADF;
    if (op==SYS_FTRUNCATE) {
        if (!s->Writable || s->RamIndex>=0) return EBADF;
        if (value>UINT32_MAX) return EFBIG;
        return ftruncate(fd,value) ? errno : 0;
    }
    if (op==SYS_FLOCK) {
        unsigned mode=value&~4u;
        if (value>15 || (mode!=1 && mode!=2 && mode!=8)) return EINVAL;
        if (!s->Entry.EfsInodeNumber && !s->Entry.DirEntryLba) return ENOTSUP;
        if (s->lockMode==mode) return 0;
        s->lockMode=0;
        if (mode==8) return 0;
        for (int i=FIRST_FILE_FD;i<MAX_OPEN_FILES;i++) {
            OpenFileSlot *other=&gOpenFiles[i];
            if (other->InUse && !other->Disconnected && other->lockMode &&
                (mode==2 || other->lockMode==2) && sameFile(&s->Entry,&other->Entry))
                return EAGAIN;
        }
        s->lockMode=mode;
        return 0;
    }
    if (!s->Entry.EfsPath[0]) return ENOTSUP;
    char path[260];
    FsDirEntry current;
    snprintf(path,sizeof path,"%c:%s",'A'+s->Entry.Drive,s->Entry.EfsPath);
    if (!FsFindPath((CHAR8 *)path,&current) || !sameFile(&current,&s->Entry)) return ENOENT;
    if (op==SYS_CHOWN) {
        int uid=(int)(value>>32),gid=(int)value;
        int err=FsSetOwnerMode(path,uid,gid,-1);
        if (!err) {
            if (uid>=0) s->Entry.uid=uid;
            if (gid>=0) s->Entry.gid=gid;
        }
        return err;
    }
    if (op==SYS_FMTIME) {
        if (s->Dirty && CommitOpenFile(fd)) return errno;
        return FsSetMtime(&current,value);
    }
    int err=FsSetOwnerMode(path,-1,-1,value&0777);
    if (!err) s->Entry.permissions=value&0777;
    return err;
}

const OsFileApi NativeFiles = {
    .Open = open, .Read = read, .Write = write, .Seek = lseek,
    .Close = NativeClose, .Fstat = fstat, .Stat = stat, .Sync = fsync,
    .Mkdir = mkdir
};

int chmod(const char *path, mode_t mode) {
    if (DevLookup(path) || ProcPath(path,NULL) || FsIsCdPath(path)) { errno = EROFS; return -1; }
    if (!path) { errno = EINVAL; return -1; }
    if (!FsSetAttributes((const CHAR8 *)path, 1,
                           (mode & (S_IWUSR | S_IWGRP | S_IWOTH)) == 0)) {
        FsDirEntry entry;
        errno = FsFindPath((const CHAR8 *)path, &entry) ? EACCES : ENOENT;
        return -1;
    }
    return 0;
}


int isatty(int file) {
    if (file >= 0 && file <= 2) {
        return 1;
    }
    if (GetFileSlot(file)) {
        errno = ENOTTY;
        return 0;
    }
    errno = EBADF;
    return 0;
}

static Emu2JmpBuf gEmu2ExitEnv;
static int        gEmu2ExitCode = 0;
volatile int gEmu2ShouldExit = 0;

_Noreturn void _exit(int status) {
    if (gInEmu2) {
        gInEmu2 = FALSE;
        gEmu2ExitCode = status;
        Emu2LongJmp(&gEmu2ExitEnv, 1);
    }

    kprintf("\n[KERNEL] Exited with code %d. System halted.\n", status);
    ArchHalt();
}

void exit(int status) {
    if (gInEmu2) {
        gInEmu2 = FALSE;
        gEmu2ExitCode = status;
        Emu2LongJmp(&gEmu2ExitEnv, 1);
    }
    _exit(status);
}


__attribute__((noinline)) int RunDosProgram(int argc, char **argv) {
    char dosCwd[260];
    snprintf(dosCwd, sizeof(dosCwd), "%s%s", currentDrive == 2 ? "C:" : "", gCwd);
    for (char *s = dosCwd; *s; s++) {
        if (*s == '/') *s = '\\';
    }
    setenv("EMU2_DRIVE_C", "/", 1);
    for (unsigned d = 3; d < FsDriveCount(); ++d) {
        if (!FsPresent(d)) continue;
        char env[] = "EMU2_DRIVE_D", root[] = "D:/";
        env[sizeof(env)-2] = root[0] = 'A' + d;
        setenv(env, root, 1);
    }
    char letter[] = {(char)('A' + currentDrive), 0};
    setenv("EMU2_DEFAULT_DRIVE", letter, 1);
    setenv("EMU2_CWD", dosCwd, 1);
    // DOS stdout shares the shell console unless the guest takes over video.
    fflush(stdout);
    JitBegin();
    gInEmu2 = TRUE;
    gEmu2ExitCode = 0;
    int rc = 0;
    if (Emu2SetJmp(&gEmu2ExitEnv) == 0) {
        rc = Emu2Run(argc, argv);
        gInEmu2 = FALSE;
    } else {
        rc = gEmu2ExitCode;
    }
    fflush(stdout);
    int restoreDisplay = Emu2UsesDisplay();
    Emu2Reset();
    BOOLEAN saved = FsFinishWindows();
    if (saved) JitFinish();
    if (restoreDisplay) ConsoleClear();
    if (!saved) {
        printf("OSR2 disk write failed\n");
        rc = 1;
    }
    Emu2ReportError();
    KbdReset();
    gStdinNonBlock = FALSE; // Restore normal blocking console stdin for C:\> shell!
    return rc;
}


int spawnve(int mode, const char *path, char *const argv[], char *const envp[]) {
    (void)mode;
    (void)envp;
    int rc = ExecPeProgram(path, argv);
    if (rc < 0) {
        errno = ENOENT;
        return -1;
    }
    return rc;
}

int execve(const char *name, char *const *argv, char *const *env) {
    (void)env;
    int rc = ExecPeProgram(name, argv);
    if (rc < 0) {
        errno = ENOENT;
        return -1;
    }
    _exit(rc);
    return -1;
}

int _execve(const char *name, char *const *argv, char *const *env) {
    return execve(name, argv, env);
}


// ==========================================
// 3. Underscore Aliases for Newlib
// ==========================================
int _open(const char *name, int flags, ...) { return open(name, flags, 0644); }
int _close(int file)                        { return close(file); }
_READ_WRITE_RETURN_TYPE _read(int file, void *ptr, size_t len)        { return read(file, ptr, len); }
_READ_WRITE_RETURN_TYPE _write(int file, const void *ptr, size_t len) { return write(file, ptr, len); }
off_t _lseek(int file, off_t ptr, int dir)                            { return lseek(file, ptr, dir); }
int _fstat(int file, struct stat *st)       { return fstat(file, st); }
int _stat(const char *file, struct stat *st){ return stat(file, st); }
int _isatty(int file)                       { return isatty(file); }

void __assert_func(const char *file, int line, const char *func, const char *failedexpr) {
    kprintf("\n[ASSERTION FAILED] \"%s\" in %s:%d (%s)\n",
            failedexpr, file, line, func ? func : "unknown");
    _exit(1);
}

void __assert(const char *file, int line, const char *failedexpr) {
    __assert_func(file, line, NULL, failedexpr);
}

int kill(int pid, int sig)  { (void)pid; (void)sig; errno = EINVAL; return -1; }
int getpid(void)            { return 1; }
int _kill(int pid, int sig) { return kill(pid, sig); }
int _getpid(void)           { return getpid(); }

int link(const char *old, const char *new)  { (void)old; (void)new; errno = EMLINK; return -1; }
int unlink(const char *name) {
    if (DevLookup(name) || ProcPath(name,NULL) || FsIsCdPath(name)) { errno = EROFS; return -1; }
    if (!name || !*name) {
        errno = EINVAL;
        return -1;
    }
    RamFileEntry *ram = FindRamFile(name);
    FsDirEntry entry;
    if (ram ? ram->IsDirectory :
        (FsFindPath((const CHAR8 *)name, &entry) && entry.IsDirectory)) {
        errno = EISDIR;
        return -1;
    }
    if (ram) {
        if (ram->Data) {
            free(ram->Data);
            ram->Data = NULL;
        }
        ram->InUse = FALSE;
        return 0;
    }
    if (FsDeletePath((const CHAR8 *)name)) return 0;
    errno = ENOENT;
    return -1;
}

int _link(const char *old, const char *new) { return link(old, new); }
int _unlink(const char *name)               { return unlink(name); }

/* This kernel has no process address-space cloning. Keep the single-process
 * compatibility path usable by running the caller as the child branch. */
int fork(void)              { errno = 0; return 0; }
int wait(int *status)       { (void)status; errno = ECHILD; return -1; }
int _fork(void)             { return fork(); }
int _wait(int *status)      { return wait(status); }

clock_t times(struct tms *buf)              { (void)buf; return -1; }
clock_t _times(struct tms *buf)             { return times(buf); }

// ===================
// Misc
// ===================
int fcntl(int fd, int cmd, ...) {
    if (fd == 0) {
        if (cmd == F_GETFL) return gStdinNonBlock ? O_NONBLOCK : 0;
        if (cmd == F_SETFL) {
            __builtin_va_list ap;
            __builtin_va_start(ap, cmd);
            int flags = __builtin_va_arg(ap, int);
            __builtin_va_end(ap);
            gStdinNonBlock = ((flags & O_NONBLOCK) != 0);
            return 0;
        }
    }
    return 0;
}

char *realpath(const char *path, char *resolved_path) {
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    char *out = resolved_path ? resolved_path : (char *)malloc(256);
    if (!out) {
        errno = ENOMEM;
        return NULL;
    }

    char full[256];
    if (!FsResolvePath(path, full)) {
        if (!resolved_path) free(out);
        errno = ENOENT;
        return NULL;
    }
    // dos_check_in_drive compares the base followed by a separator.
    if (!full[3]) full[2] = 0;
    strcpy(out, full[0] == 'C' ? full + 2 : full);
    return out;
}


int ftruncate(int fd, off_t length) {
    OpenFileSlot *slot = GetFileSlot(fd);
    if (!slot || !slot->Writable) {
        errno = EROFS;
        return -1;
    }
    if (length < 0 || (uint64_t)length > UINT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (slot->RamIndex >= 0) {
        RamFileEntry *ram = &gRamFiles[slot->RamIndex];
        ram->Size = (UINT32)length;
        slot->Size = (UINT32)length;
        return 0;
    }
    UINT8 *data = HeapTryRealloc(slot->DataCache, (size_t)length);
    if (length && !data) { errno = ENOMEM; return -1; }
    if ((UINT32)length > slot->Size) memset(data + slot->Size, 0, (UINT32)length - slot->Size);
    slot->DataCache = data;
    slot->Dirty = TRUE;
    slot->Size = (UINT32)length;
    slot->Capacity = (UINT32)length;
    /* File contents are held in DataCache until close().  Committing here
       would replace the FAT chain while the DOS handle is still open; DOS
       commonly follows a zero-length truncate with more writes on that same
       handle.  Let close() publish the final size and chain in one operation. */
    return 0;
}

int mkdir(const char *path, mode_t mode) {
    if (DevLookup(path) || ProcPath(path,NULL) || FsIsCdPath(path)) { errno = EROFS; return -1; }
    (void)mode;
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    if (FsCreateMode((const CHAR8 *)path,TRUE,NULL,mode&0755)) return 0;
    errno = ENOSPC;
    return -1;
}

int rmdir(const char *path) {
    if (DevLookup(path) || ProcPath(path,NULL) || FsIsCdPath(path)) { errno = EROFS; return -1; }
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    RamFileEntry *ram = FindRamFile(path);
    if (ram && ram->IsDirectory) {
        ram->InUse = FALSE;
        return 0;
    }
    if (FsDeletePath((const CHAR8 *)path)) return 0;
    errno = ENOENT;
    return -1;
}

int dup(int oldfd) {
    (void)oldfd;
    errno = EMFILE;
    return -1;
}

int dup2(int oldfd, int newfd) {
    (void)oldfd; (void)newfd;
    errno = EBADF;
    return -1;
}

int execv(const char *path, char *const argv[]) {
    return execve(path, argv, environ);
}

int sigaction(int signum, const struct sigaction *act, struct sigaction *oldact) {
    (void)signum; (void)act;
    if (oldact) memset(oldact, 0, sizeof(struct sigaction));
    return 0;
}

int setitimer(int which, const struct itimerval *new_value, struct itimerval *old_value) {
    (void)which; (void)new_value;
    if (old_value) memset(old_value, 0, sizeof(struct itimerval));
    return 0;
}

int chdir(const char *path) {
    if (!path || !*path) {
        errno = ENOENT;
        return -1;
    }

    char target[256];
    FsDirEntry entry;
    if (!FsResolvePath(path, target)) { errno = ENOENT; return -1; }
    int node=DevLookup(target);
    if (node) {
        if (DevList(node,NULL,0)<0) return -1;
        currentDrive=2;
        strcpy(gCwd,target+2);
        return 0;
    }
    if (ProcPath(target,NULL)) {
        if (ProcList(target,NULL,0)<0) return -1;
        currentDrive=2;
        strcpy(gCwd,target+2);
        return 0;
    }
#ifdef EDOS_FUSE
    if (FusePath(target)) {
        struct stat st;
        if (FuseStat(target,&st)) return -1;
        if (!S_ISDIR(st.st_mode)) { errno=ENOTDIR; return -1; }
        currentDrive=2;
        strcpy(gCwd,target+2);
        return 0;
    }
#endif
    RamFileEntry *ram = FindRamFile(target);
    if ((!ram || !ram->IsDirectory) &&
        (!FsFindPath((const CHAR8 *)target, &entry) || !entry.IsDirectory)) {
        errno = ENOENT;
        return -1;
    }
    char logical[256];
    if (!normalizePath(path,logical)) { errno=ENOENT; return -1; }
    if (target[0]!='C' && logical[0]=='C') {
        logical[7]=target[0];
        currentDrive=2;
        strcpy(gCwd,logical+2);
        strcpy(driveDirs[target[0]-'A'],target);
        return 0;
    }
    currentDrive = target[0] - 'A';
    strcpy(gCwd, currentDrive == 2 ? target + 2 : target);
    return 0;
}

int rename(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) {
        errno = EINVAL;
        return -1;
    }
    if (DevLookup(oldpath) || ProcPath(oldpath,NULL) || DevLookup(newpath) || ProcPath(newpath,NULL) || FsIsCdPath(oldpath) || FsIsCdPath(newpath)) {
        errno = EROFS;
        return -1;
    }
    // Fix: strcasecmp returns 0 when identical!
    if (strcasecmp(oldpath, newpath) == 0) {
        return 0;
    }

    RamFileEntry *ram = FindRamFile(oldpath);
    if (!ram) {
        FsDirEntry src;
        if (!FsFindPath((const CHAR8 *)oldpath, &src)) {
            errno = ENOENT;
            return -1;
        }

        FsDirEntry target;
        if (FsPathDrive(oldpath) != FsPathDrive(newpath)) { errno = EXDEV; return -1; }
        char dest[256];
        if (!FsResolvePath(newpath,dest)) { errno = ENOENT; return -1; }
        if (FsTmpPath(src.Drive,src.EfsPath) != FsTmpPath(dest[0]-'A',dest+2)) {
            errno = EXDEV;
            return -1;
        }
        if (!src.EfsPath[0] && FsFindPath((const CHAR8 *)newpath, &target)) {
            if (target.Attributes & 0x01) { // Read-only attribute
                errno = EACCES;
                return -1;
            }
            // Unlink existing destination first so FAT doesn't get duplicate entries
            // and QEMU vvfat doesn't abort on rename-over-existing
            if (!FsDeletePath((const CHAR8 *)newpath)) { // use your FAT unlink helper
                errno = EIO;
                return -1;
            }
        }

        if (FsRenamePath((const CHAR8 *)oldpath, (const CHAR8 *)newpath)) {
            return 0;
        }
        errno = EIO;
        return -1;
    }

    RamFileEntry *dst = FindRamFile(newpath);
    if (dst && dst != ram) {
        if (dst->Data) free(dst->Data);
        dst->InUse = FALSE;
    }
    NormalizeOverlayPath(newpath, ram->Path, sizeof(ram->Path));
    return 0;
}

char *getcwd(char *buf, size_t size) {
    if (!buf || size == 0) { errno = EINVAL; return NULL; }
    strncpy(buf, gCwd, size - 1);
    buf[size - 1] = '\0';
    return buf;
}

const char *GetCurrentWorkingDir(void) {
    return gCwd;
}

BOOLEAN OverlayDirExists(const char *dirPath) {
    RamFileEntry *ram = FindRamFile(dirPath);
    return (ram && ram->IsDirectory) ? TRUE : FALSE;
}

uint32_t OverlayListDir(const char *dirPath, FsDirEntry *outEntries, uint32_t maxEntries, uint32_t existingCount) {
    char normDir[256];
    NormalizeOverlayPath(dirPath, normDir, sizeof(normDir));
    size_t dirLen = strlen(normDir);
    uint32_t count = existingCount;

    for (int i = 0; i < MAX_RAM_FILES && count < maxEntries; i++) {
        if (!gRamFiles[i].InUse) continue;
        const char *p = gRamFiles[i].Path;

        // Match direct children of normDir
        const char *child = NULL;
        if (dirLen == 1 && normDir[0] == '/') {
            if (p[0] == '/' && p[1] != '\0') child = p + 1;
        } else if (strncmp(p, normDir, dirLen) == 0 && p[dirLen] == '/') {
            child = p + dirLen + 1;
        }
        if (!child || !child[0] || strchr(child, '/') != NULL) continue;

        // Deduplicate against FAT32 entries already listed
        BOOLEAN dup = FALSE;
        for (uint32_t k = 0; k < existingCount; k++) {
            if (strcasecmp((const char *)outEntries[k].Name, child) == 0 ||
                strcasecmp((const char *)outEntries[k].LongName, child) == 0) {
                dup = TRUE;
                break;
                }
        }
        if (dup) continue;

        memset(&outEntries[count], 0, sizeof(FsDirEntry));
        strncpy((char *)outEntries[count].Name, child, sizeof(outEntries[count].Name) - 1);
        strncpy((char *)outEntries[count].LongName, child, sizeof(outEntries[count].LongName) - 1);
        outEntries[count].IsDirectory = gRamFiles[i].IsDirectory;
        outEntries[count].FileSize    = gRamFiles[i].Size;
        count++;
    }
    return count;
}

void *zcalloc(void *opaque, unsigned items, unsigned size) {
    (void)opaque;
    return calloc((size_t)items, (size_t)size);
}

void zcfree(void *opaque, void *ptr) {
    (void)opaque;
    free(ptr);
}

int access(const char *pathname, int mode) {
    (void)mode;
    struct stat st;
    return stat(pathname, &st);
}

int execvp(const char *file, char *const argv[]) {
    (void)file;
    (void)argv;
    errno = ENOSYS;
    return -1;
}

int pipe(int pipefd[2]) {
    (void)pipefd;
    errno = ENOSYS;
    return -1;
}

// Kernel-hosted ncurses (Setup) reads the keyboard directly. Only Ring 3
// programs need to change the terminal signal policy.
int edos_tty_raw(int enabled) {
    (void)enabled;
    return 0;
}
