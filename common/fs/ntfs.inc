// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// The daemon owns the filesystem. The kernel exposes only its bounded sectors.
// Detached slots stay reserved until the last reference to the old disk closes.
#include "ntfs_volume.h"
static struct {
    unsigned disk;
    UINT64 start, count;
    int online, busy;
} ntfsVolumes[NTFS_SLOTS];

static int ntfsProbe(unsigned disk,UINT64 start,UINT64 limit,const UINT8 *boot) {
    if (memcmp(boot+3,"NTFS    ",8) || boot[510]!=0x55 || boot[511]!=0xaa) return 0;
    UINT64 last;
    memcpy(&last,boot+40,sizeof last);
    UINT32 sectors;
    char model[41],serial[21];
    if (boot[11]!=0 || boot[12]!=2 || !last || last>=limit ||
        !DiskIdentify(disk,&sectors,model,serial) || start>=sectors || last>=sectors-start) return 1;
    int slot=-1;
    for (unsigned i=0;i<NTFS_SLOTS;i++) {
        __typeof__(*ntfsVolumes) *v=ntfsVolumes+i;
        if (v->online && v->disk==disk && start<v->start+v->count && v->start<=start+last) return 1;
        if (slot<0 && !v->online && !v->busy) slot=i;
    }
    if (slot>=0) {
        ntfsVolumes[slot]=(__typeof__(*ntfsVolumes)){disk,start,last+1,1,0};
        FsSerialPrintf("NTFS: /dev/ntfs%u disk %u LBA %llu\n",slot,disk,start);
    }
    return 1;
}

static void ntfsDetach(unsigned disk) {
    for (unsigned i=0;i<NTFS_SLOTS;i++)
        if (ntfsVolumes[i].disk==disk) ntfsVolumes[i].online=0;
}

UINT64 NtfsSize(unsigned i) {
    return i<NTFS_SLOTS && ntfsVolumes[i].online ? ntfsVolumes[i].count*512 : 0;
}

int NtfsClaim(unsigned i) {
    if (UserUid()) return EACCES;
    if (!NtfsSize(i)) return ENODEV;
    if (ntfsVolumes[i].busy) return EBUSY;
    ntfsVolumes[i].busy=1;
    return 0;
}

int NtfsFlush(unsigned i) {
    return NtfsSize(i) && DiskFlush(ntfsVolumes[i].disk) ? 0 : EIO;
}

int NtfsRelease(unsigned i) {
    int error=NtfsFlush(i);
    ntfsVolumes[i].busy=0;
    return error;
}

intptr_t NtfsTransfer(unsigned i,size_t *offset,void *buf,size_t len,int write) {
    UINT64 size=NtfsSize(i);
    if (!size) return -ENODEV;
    if (UserUid()) return -EACCES;
    if (*offset>=size) return write ? -ENOSPC : 0;
    if (len>size-*offset) {
        if (write) return -ENOSPC;
        len=size-*offset;
    }
    unsigned disk=ntfsVolumes[i].disk;
    size_t done=0;
    UINT8 bounce[4096];
    while (done<len) {
        UINT64 lba=ntfsVolumes[i].start+*offset/512;
        unsigned skip=*offset%512;
        size_t n=len-done;
        if (n>sizeof bounce-skip) n=sizeof bounce-skip;
        unsigned sectors=(skip+n+511)/512;
        if ((!write || skip || n%512) && !DiskReadSectors(disk,lba,sectors,bounce)) break;
        if (write) {
            memcpy(bounce+skip,(UINT8 *)buf+done,n);
            if (!DiskWriteSectors(disk,lba,sectors,bounce)) break;
        } else memcpy((UINT8 *)buf+done,bounce+skip,n);
        *offset+=n;
        done+=n;
    }
    return done ? (intptr_t)done : -EIO;
}
