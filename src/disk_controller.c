//
// Created by Jiamei on 2026/12/17.
//

#include "disk_controller.h"
#include <efi64dos/pci.h>
#include <string.h>
#include <serial.h>

static inline UINT16 inw(UINT16 port) {
    UINT16 ret;
    __asm__ __volatile__("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outw(UINT16 port, UINT16 val) {
    __asm__ __volatile__("outw %0, %1" : : "a"(val), "Nd"(port));
}

#define MAX_DISKS 24
static unsigned ideCount, ahciCount;
static UINT8 ideDevices[4];
static unsigned ideIndex;
static UINT16 IdePort(unsigned device) { return device < 2 ? 0x1F0 : 0x170; }
static UINT8 IdeSelect(unsigned device) { return (device & 1) ? 0xB0 : 0xA0; }
unsigned DiskCount(void) { return ideCount + ahciCount; }

static DiskBusType gActiveBus = DISK_BUS_NONE;

// ==========================================
// 2. Backend A: Legacy / PCI IDE ATA PIO
// ==========================================
#define ATA_PRIMARY_IO   0x1F0
#define ATA_PRIMARY_CTRL 0x3F6

#define ATA_SR_BSY  0x80
#define ATA_SR_DRQ  0x08
#define ATA_SR_ERR  0x01

static BOOLEAN IdeWaitReady(UINT16 ioBase) {
    for (UINT32 i = 0; i < 1000000; i++) {
        UINT8 st = inb(ioBase + 7);
        if (!(st & ATA_SR_BSY)) {
            if (st & ATA_SR_ERR) return FALSE;
            if (st & ATA_SR_DRQ) return TRUE;
        }
    }
    return FALSE;
}

static UINT8 ideBlock[4];
static UINT16 ideIdentify[4][256];

// A write must complete before another command (including CACHE FLUSH).
static BOOLEAN IdeComplete(UINT16 port) {
    for (unsigned i = 0; i < 4; i++) (void)inb(port + 0x206);
    for (unsigned i = 0; i < 1000000; i++) {
        UINT8 status = inb(port + 7);
        if (!(status & ATA_SR_BSY)) {
            if (status & (ATA_SR_ERR | 0x20)) return FALSE;
            if (!(status & ATA_SR_DRQ)) return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN IdeProbeDrive(unsigned device) {
    UINT16 ioBase = IdePort(device);
    UINT8 driveSel = IdeSelect(device);
    outb(ioBase + 6, driveSel);
    for (int i = 0; i < 4; i++) (void)inb(ioBase + 0x206); // 400ns delay

    outb(ioBase + 2, 0);
    outb(ioBase + 3, 0);
    outb(ioBase + 4, 0);
    outb(ioBase + 5, 0);
    outb(ioBase + 7, 0xEC); // IDENTIFY DEVICE

    UINT8 st = inb(ioBase + 7);
    if (st == 0 || st == 0xFF) return FALSE;

    while ((st & ATA_SR_BSY) != 0) {
        st = inb(ioBase + 7);
    }

    UINT8 lbaMid = inb(ioBase + 4);
    UINT8 lbaHi  = inb(ioBase + 5);
    if (lbaMid != 0 || lbaHi != 0) return FALSE;

    if (!IdeWaitReady(ioBase)) return FALSE;

    UINT16 *identify = ideIdentify[device];
    for (int i = 0; i < 256; i++) identify[i] = inw(ioBase);
    // Negotiate up to 8 KiB per DRQ. Older devices retain ordinary PIO.
    ideBlock[device] = 1;
    unsigned max = identify[47] & 255;
    if (max >= 2 && max <= 128 && !(max & (max - 1)) && IdeComplete(ioBase)) {
        UINT8 block = max > 16 ? 16 : max;
        outb(ioBase + 2, block);
        outb(ioBase + 7, 0xc6); // SET MULTIPLE MODE
        if (IdeComplete(ioBase)) ideBlock[device] = block;
    }
    return TRUE;
}

static BOOLEAN IdeReadSectors(UINT64 lba, UINT32 count, void *buffer) {
    if (count == 0 || count > 255) return FALSE;
    UINT16 *dst = (UINT16 *)buffer;

    if (lba >= (1U << 28) || count > (1U << 28) - lba) return FALSE;
    UINT16 port = IdePort(ideIndex);
    outb(port + 6, IdeSelect(ideIndex) | 0x40 | (UINT8)(lba >> 24));
    for (int i = 0; i < 4; ++i) (void)inb(port + 0x206);
    while (inb(port + 7) & ATA_SR_BSY) {}
    outb(port + 2, (UINT8)count);
    outb(port + 3, (UINT8)(lba & 0xFF));
    outb(port + 4, (UINT8)((lba >> 8) & 0xFF));
    outb(port + 5, (UINT8)((lba >> 16) & 0xFF));
    unsigned block = ideBlock[ideIndex];
    outb(port + 7, block > 1 ? 0xc4 : 0x20); // READ MULTIPLE or READ SECTORS
    while (count) {
        if (!IdeWaitReady(port)) return FALSE;
        unsigned run = count < block ? count : block;
        UINTN words = run * 256;
        __asm__ volatile("cld; rep insw" : "+D"(dst), "+c"(words) : "d"(port) : "memory");
        count -= run;
    }
    return TRUE;
}

// ==========================================
// 3. Backend B: AHCI SATA (MMIO + DMA)
// ==========================================
#pragma pack(push, 1)
typedef volatile struct {
    UINT32 clb;
    UINT32 clbu;
    UINT32 fb;
    UINT32 fbu;
    UINT32 is;
    UINT32 ie;
    UINT32 cmd;
    UINT32 rsv0;
    UINT32 tfd;
    UINT32 sig;
    UINT32 ssts;
    UINT32 sctl;
    UINT32 serr;
    UINT32 sact;
    UINT32 ci;
    UINT32 sntf;
    UINT32 fbs;
    UINT32 rsv1[11];
    UINT32 vendor[4];
} HbaPort;

typedef volatile struct {
    UINT32 cap;
    UINT32 ghc;
    UINT32 is;
    UINT32 pi;
    UINT32 vs;
    UINT32 ccc_ctl;
    UINT32 ccc_pts;
    UINT32 em_loc;
    UINT32 em_ctl;
    UINT32 cap2;
    UINT32 bohc;
    UINT8  rsv[0xA0 - 0x2C];
    UINT8  vendor[0x100 - 0xA0];
    HbaPort ports[32];
} HbaMem;

typedef struct {
    UINT8  cfl : 5;
    UINT8  a   : 1;
    UINT8  w   : 1;
    UINT8  p   : 1;
    UINT8  r   : 1;
    UINT8  b   : 1;
    UINT8  c   : 1;
    UINT8  rsv0 : 1;
    UINT8  pmp : 4;
    UINT16 prdtl;
    volatile UINT32 prdbc;
    UINT32 ctba;
    UINT32 ctbau;
    UINT32 rsv1[4];
} HbaCmdHeader;

typedef struct {
    UINT32 dba;
    UINT32 dbau;
    UINT32 rsv0;
    UINT32 dbc : 22;
    UINT32 rsv1 : 9;
    UINT32 i : 1;
} HbaPrdtEntry;

typedef struct {
    UINT8 cfis[64];
    UINT8 acmd[16];
    UINT8 rsv[48];
    HbaPrdtEntry prdt[1];
} HbaCmdTable;

typedef struct {
    UINT8  fis_type;
    UINT8  pmport : 4;
    UINT8  rsv0 : 3;
    UINT8  c : 1;
    UINT8  command;
    UINT8  featurel;
    UINT8  lba0;
    UINT8  lba1;
    UINT8  lba2;
    UINT8  device;
    UINT8  lba3;
    UINT8  lba4;
    UINT8  lba5;
    UINT8  featureh;
    UINT8  countl;
    UINT8  counth;
    UINT8  icc;
    UINT8  control;
    UINT8  rsv1[4];
} FisRegH2D;
#pragma pack(pop)

static __attribute__((aligned(1024))) UINT8 commandLists[MAX_DISKS][1024];
static __attribute__((aligned(256)))  UINT8 fisBuffers[MAX_DISKS][256];
static __attribute__((aligned(128)))  UINT8 gAhciCmdTable[256];
static __attribute__((aligned(4096))) UINT8 gAhciDmaBounce[128 * 1024];

static HbaPort *ports[MAX_DISKS];
static unsigned ahciIndex, sataCdCount;
static int sataCd = -1;
#define gAhciPort (ports[ahciIndex])
#define gAhciCmdList (commandLists[ahciIndex])
#define gAhciFis (fisBuffers[ahciIndex])

static BOOLEAN AhciInitPort(UINT64 abar) {
    HbaMem *hba = (HbaMem *)(UINTN)abar;
    hba->ghc |= (1U << 31); // Enable AHCI mode (AE)

    UINT32 pi = hba->pi;
    for (UINT32 i = 0; i < 32; i++) {
        if (!(pi & (1U << i))) continue;
        HbaPort *port = &hba->ports[i];

        UINT32 ssts = port->ssts;
        UINT8 det = ssts & 0x0F;
        UINT8 ipm = (ssts >> 8) & 0x0F;
        BOOLEAN optical = port->sig == 0xeb140101;
        if (det != 3 || ipm != 1 || (!optical && port->sig != 0x00000101)) continue;
        if (ahciCount + sataCdCount == MAX_DISKS) break;

        port->cmd &= ~((1U << 0) | (1U << 4));
        while (port->cmd & ((1U << 15) | (1U << 14))) {}

        // Allocate optical slots from the high end so disk indexes stay dense.
        ahciIndex = optical ? MAX_DISKS - 1 - sataCdCount++ : ahciCount++;
        memset(gAhciCmdList, 0, sizeof(gAhciCmdList));
        memset(gAhciFis, 0, sizeof(gAhciFis));
        memset(gAhciCmdTable, 0, sizeof(gAhciCmdTable));

        port->clb  = (UINT32)(UINTN)gAhciCmdList;
        port->clbu = (UINT32)((UINT64)(UINTN)gAhciCmdList >> 32);
        port->fb   = (UINT32)(UINTN)gAhciFis;
        port->fbu  = (UINT32)((UINT64)(UINTN)gAhciFis >> 32);

        HbaCmdHeader *cmdHdr = (HbaCmdHeader *)gAhciCmdList;
        cmdHdr[0].ctba  = (UINT32)(UINTN)gAhciCmdTable;
        cmdHdr[0].ctbau = (UINT32)((UINT64)(UINTN)gAhciCmdTable >> 32);

        port->serr = 0xFFFFFFFF;
        port->is   = 0xFFFFFFFF;

        port->cmd |= (1U << 4);
        port->cmd |= (1U << 0);

        ports[ahciIndex] = port;
    }
    return ahciCount != 0;
}

static BOOLEAN AhciReadSectors(UINT64 lba, UINT32 count, void *buffer, BOOLEAN identify) {
    if (!gAhciPort || count == 0) return FALSE;

    UINT8 *dst = (UINT8 *)buffer;
    while (count > 0) {
        UINT32 limit = sizeof(gAhciDmaBounce) / 512;
        UINT32 chunk = count > limit ? limit : count;

        while ((gAhciPort->tfd & (0x80 | 0x08)) != 0) {}
        gAhciPort->is = 0xFFFFFFFF;

        HbaCmdHeader *cmdHdr = (HbaCmdHeader *)gAhciCmdList;
        cmdHdr[0].cfl   = sizeof(FisRegH2D) / sizeof(UINT32);
        cmdHdr[0].w     = 0;
        cmdHdr[0].prdtl = 1;
        cmdHdr[0].prdbc = 0;

        HbaCmdTable *tbl = (HbaCmdTable *)gAhciCmdTable;
        memset(tbl, 0, sizeof(HbaCmdTable));

        tbl->prdt[0].dba  = (UINT32)(UINTN)gAhciDmaBounce;
        tbl->prdt[0].dbau = (UINT32)((UINT64)(UINTN)gAhciDmaBounce >> 32);
        tbl->prdt[0].dbc  = (chunk * 512) - 1;
        tbl->prdt[0].i    = 1;

        FisRegH2D *fis = (FisRegH2D *)tbl->cfis;
        fis->fis_type = 0x27;
        fis->c        = 1;
        fis->command  = identify ? 0xec : 0x25; // IDENTIFY DEVICE or READ DMA EXT
        fis->device   = 1 << 6;
        fis->lba0     = (UINT8)(lba & 0xFF);
        fis->lba1     = (UINT8)((lba >> 8) & 0xFF);
        fis->lba2     = (UINT8)((lba >> 16) & 0xFF);
        fis->lba3     = (UINT8)((lba >> 24) & 0xFF);
        fis->lba4     = (UINT8)((lba >> 32) & 0xFF);
        fis->lba5     = (UINT8)((lba >> 40) & 0xFF);
        fis->countl   = (UINT8)(chunk & 0xFF);
        fis->counth   = (UINT8)((chunk >> 8) & 0xFF);

        __asm__ volatile("" ::: "memory");
        gAhciPort->ci = 1U;
        while (gAhciPort->ci & 1U) {
            if (gAhciPort->is & (1U << 30)) return FALSE;
        }
        __asm__ volatile("" ::: "memory");
        if (gAhciPort->is & (1U << 30)) return FALSE;

        memcpy(dst, gAhciDmaBounce, chunk * 512);
        dst   += chunk * 512;
        lba   += chunk;
        count -= chunk;
    }
    return TRUE;
}

static BOOLEAN AhciReadCd(UINT32 block, UINT8 *dest) {
    ahciIndex = sataCd;
    HbaCmdHeader *header = (HbaCmdHeader *)gAhciCmdList;
    HbaCmdTable *table = (HbaCmdTable *)gAhciCmdTable;
    memset(table, 0, sizeof(*table));
    header->cfl = sizeof(FisRegH2D) / 4;
    header->a = 1;
    header->prdtl = 1;
    header->prdbc = 0;
    table->prdt[0].dba = (UINT32)(UINTN)gAhciDmaBounce;
    table->prdt[0].dbau = (UINT32)((UINT64)(UINTN)gAhciDmaBounce >> 32);
    table->prdt[0].dbc = 2047;
    FisRegH2D *fis = (FisRegH2D *)table->cfis;
    fis->fis_type = 0x27;
    fis->c = 1;
    fis->command = 0xa0;
    fis->featurel = 1; // DMA
    fis->lba2 = 8;
    UINT8 cmd[12] = {0x28, 0, block >> 24, block >> 16, block >> 8, block, 0, 0, 1};
    memcpy(table->acmd, cmd, sizeof(cmd));
    gAhciPort->is = 0xffffffff;
    gAhciPort->ci = 1;
    for (unsigned n = 0; n < 1000000; ++n) {
        if (gAhciPort->is & (1U << 30)) return FALSE;
        if (!(gAhciPort->ci & 1)) {
            if (header->prdbc != 2048) return FALSE;
            memcpy(dest, gAhciDmaBounce, 2048);
            return TRUE;
        }
    }
    return FALSE;
}

// 5. PCI Bus Scanner & Unified Dispatch
// ==========================================
BOOLEAN DiskControllerInit(VOID) {
    gActiveBus = DISK_BUS_NONE;
    ideCount = ahciCount = sataCdCount = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (IdeProbeDrive(i)) ideDevices[ideCount++] = i;

    for (UINT8 bus = 0; bus < 8; bus++) {
        for (UINT8 slot = 0; slot < 32; slot++) {
            for (UINT8 func = 0; func < 8; func++) {
                UINT16 bdf = (bus << 8) | (slot << 3) | func;
                UINT32 id = PciReadConfig(bdf, 0x00);
                UINT16 vendor = (UINT16)(id & 0xFFFF);
                if (vendor == 0xFFFF) {
                    if (func == 0) break;
                    continue;
                }
                UINT32 classReg = PciReadConfig(bdf, 0x08);
                UINT8 baseClass = (UINT8)(classReg >> 24);
                UINT8 subClass  = (UINT8)(classReg >> 16);
                if (baseClass != 0x01) continue;
                UINT32 cmd = PciReadConfig(bdf, 0x04);
                PciSetCommand(bdf, cmd | 0x07);
                if (subClass == 0x06) {
                    UINT32 bar5 = PciReadConfig(bdf, 0x24);
                    UINT64 abar = (UINT64)(bar5 & 0xFFFFFFF0);
                    if (abar) AhciInitPort(abar);
                }
            }
        }
    }
    if (ideCount) gActiveBus = DISK_BUS_IDE_PIO;
    else if (ahciCount) gActiveBus = DISK_BUS_AHCI_SATA;
    return DiskCount() != 0;
}
DiskBusType DiskGetActiveBus(VOID) {
    return gActiveBus;
}
static void IdentifyText(const UINT16 *words, char *out, unsigned length) {
    for (unsigned i=0; i<length; ++i) {
        UINT8 c = words[i/2] >> ((i&1) ? 0 : 8);
        out[i] = c >= 32 && c < 127 ? c : ' ';
    }
    while (length && out[length-1]==' ') --length;
    out[length]=0;
}

BOOLEAN DiskIdentify(unsigned disk, UINT32 *sectors, char model[41], char serial[21]) {
    UINT16 words[256];
    if (disk >= DiskCount()) return FALSE;
    if (disk < ideCount) memcpy(words, ideIdentify[ideDevices[disk]], sizeof words);
    else {
        ahciIndex = disk - ideCount;
        if (!AhciReadSectors(0, 1, words, TRUE)) return FALSE;
    }
    if (!(words[49] & (1<<9)) || ((words[106] & 0xd000) == 0x5000 &&
        (words[117] != 256 || words[118]))) return FALSE;
    UINT64 count = words[60] | ((UINT64)words[61]<<16);
    if (words[83] & (1<<10)) memcpy(&count, words+100, sizeof count);
    // Never truncate a disk to the limits of MBR or the IDE PIO driver.
    if (!count || count > 0xffffffffULL || (disk < ideCount && count > (1U<<28))) return FALSE;
    *sectors = (UINT32)count;
    IdentifyText(words+27, model, 40);
    IdentifyText(words+10, serial, 20);
    return TRUE;
}

static BOOLEAN ReadPhysical(unsigned disk, UINT64 Lba, UINT32 SectorCount, VOID *Buffer) {
    if (disk >= DiskCount() || !Buffer || !SectorCount) return FALSE;
    if (disk < ideCount) {
        ideIndex = ideDevices[disk];
        return IdeReadSectors(Lba, SectorCount, Buffer);
    }
    ahciIndex = disk - ideCount;
    return AhciReadSectors(Lba, SectorCount, Buffer, FALSE);
}

// Disk transfers are synchronous on this uniprocessor. No controller path
// yields or runs from IRQ context. Never cache data from a failed transfer.
enum { CACHE_LINES=256, SECTORS=8 };
typedef struct {
    UINT64 block, stamp;
    unsigned disk, valid;
    UINT8 data[4096];
} CacheLine;
static CacheLine cache[CACHE_LINES];
static UINT64 hits, misses, sequence;

void DiskCacheStats(UINT64 *h,UINT64 *m) {
    *h=hits;
    *m=misses;
}

void DiskInvalidate(unsigned disk, UINT64 lba, UINT32 count) {
    if (!count) return;
    UINT64 first=lba/SECTORS, last=(lba+count-1)/SECTORS;
    for (unsigned i=0;i<CACHE_LINES;i++) {
        CacheLine *line=cache+i;
        if (line->disk==disk && line->block>=first && line->block<=last)
            line->valid=0;
    }
}

static CacheLine *lookup(unsigned disk,UINT64 block) {
    CacheLine *oldest=cache;
    for (unsigned i=0;i<CACHE_LINES;i++) {
        CacheLine *line=cache+i;
        if (line->valid && line->block==block && line->disk==disk) return line;
        if (!line->valid || (oldest->valid && line->stamp<oldest->stamp)) oldest=line;
    }
    oldest->disk=disk;
    oldest->block=block;
    oldest->valid=0;
    return oldest;
}

BOOLEAN DiskReadSectors(unsigned disk,UINT64 lba,UINT32 count,VOID *buffer) {
    if (disk>=DiskCount() || !buffer || !count || lba>UINT64_MAX-count) return FALSE;
    UINT8 *out=buffer;
    while (count) {
        unsigned offset=lba%SECTORS, n=SECTORS-offset;
        if (n>count) n=count;
        unsigned mask=((1u<<n)-1)<<offset;
        CacheLine *line=lookup(disk,lba/SECTORS);
        UINT8 *data=line->data+512*offset;
        if ((line->valid&mask)==mask) ++hits;
        else {
            ++misses;
            // Partial fills avoid reading beyond the end of a device.
            line->valid&=~mask;
            if (!ReadPhysical(disk,lba,n,data)) return FALSE;
            line->valid|=mask;
        }
        line->stamp=++sequence;
        memcpy(out,data,n*512);
        lba+=n;
        count-=n;
        out+=n*512;
    }
    return TRUE;
}

static BOOLEAN IdeWriteSectors(UINT64 lba, UINT32 count, const void *buffer) {
    if (count == 0 || count > 255) return FALSE;
    const UINT16 *src = (const UINT16 *)buffer;

    if (lba >= (1U << 28) || count > (1U << 28) - lba) return FALSE;
    UINT16 port = IdePort(ideIndex);
    outb(port + 6, IdeSelect(ideIndex) | 0x40 | (UINT8)(lba >> 24));
    for (int i = 0; i < 4; ++i) (void)inb(port + 0x206);
    while (inb(port + 7) & ATA_SR_BSY) {}
    outb(port + 2, (UINT8)count);
    outb(port + 3, (UINT8)(lba & 0xFF));
    outb(port + 4, (UINT8)((lba >> 8) & 0xFF));
    outb(port + 5, (UINT8)((lba >> 16) & 0xFF));
    unsigned block = ideBlock[ideIndex];
    outb(port + 7, block > 1 ? 0xc5 : 0x30); // WRITE MULTIPLE or WRITE SECTORS
    while (count) {
        if (!IdeWaitReady(port)) return FALSE;
        unsigned run = count < block ? count : block;
        UINTN words = run * 256;
        __asm__ volatile("cld; rep outsw" : "+S"(src), "+c"(words) : "d"(port) : "memory");
        count -= run;
    }
    if (!IdeComplete(port)) return FALSE;
    outb(port + 7, 0xE7); // CACHE FLUSH
    return IdeComplete(port);
}

static BOOLEAN AhciWriteSectors(UINT64 lba, UINT32 count, const void *buffer) {
    if (!gAhciPort || count == 0) return FALSE;

    const UINT8 *src = (const UINT8 *)buffer;
    while (count > 0) {
        UINT32 limit = sizeof(gAhciDmaBounce) / 512;
        UINT32 chunk = count > limit ? limit : count;

        while ((gAhciPort->tfd & (0x80 | 0x08)) != 0) {}
        gAhciPort->is = 0xFFFFFFFF;

        memcpy(gAhciDmaBounce, src, chunk * 512);

        HbaCmdHeader *cmdHdr = (HbaCmdHeader *)gAhciCmdList;
        cmdHdr[0].cfl   = sizeof(FisRegH2D) / sizeof(UINT32);
        cmdHdr[0].w     = 1; // Host-to-Device write
        cmdHdr[0].prdtl = 1;
        cmdHdr[0].prdbc = 0;

        HbaCmdTable *tbl = (HbaCmdTable *)gAhciCmdTable;
        memset(tbl, 0, sizeof(HbaCmdTable));

        tbl->prdt[0].dba  = (UINT32)(UINTN)gAhciDmaBounce;
        tbl->prdt[0].dbau = (UINT32)((UINT64)(UINTN)gAhciDmaBounce >> 32);
        tbl->prdt[0].dbc  = (chunk * 512) - 1;
        tbl->prdt[0].i    = 1;

        FisRegH2D *fis = (FisRegH2D *)tbl->cfis;
        fis->fis_type = 0x27;
        fis->c        = 1;
        fis->command  = 0x35; // ATA WRITE DMA EXT (48-bit LBA)
        fis->device   = 1 << 6;
        fis->lba0     = (UINT8)(lba & 0xFF);
        fis->lba1     = (UINT8)((lba >> 8) & 0xFF);
        fis->lba2     = (UINT8)((lba >> 16) & 0xFF);
        fis->lba3     = (UINT8)((lba >> 24) & 0xFF);
        fis->lba4     = (UINT8)((lba >> 32) & 0xFF);
        fis->lba5     = (UINT8)((lba >> 40) & 0xFF);
        fis->countl   = (UINT8)(chunk & 0xFF);
        fis->counth   = (UINT8)((chunk >> 8) & 0xFF);

        __asm__ volatile("" ::: "memory");
        gAhciPort->ci = 1U;
        while (gAhciPort->ci & 1U) {
            if (gAhciPort->is & (1U << 30)) return FALSE;
        }
        __asm__ volatile("" ::: "memory");
        if (gAhciPort->is & (1U << 30)) return FALSE;

        src   += chunk * 512;
        lba   += chunk;
        count -= chunk;
    }
    return TRUE;
}

BOOLEAN DiskFlush(unsigned disk) {
    if (disk >= DiskCount()) return FALSE;
    if (disk < ideCount) return TRUE; // IdeWriteSectors issues CACHE FLUSH.
    ahciIndex = disk - ideCount;
    HbaCmdHeader *header = (HbaCmdHeader *)gAhciCmdList;
    HbaCmdTable *table = (HbaCmdTable *)gAhciCmdTable;
    memset(table, 0, sizeof(*table));
    header->cfl = sizeof(FisRegH2D) / sizeof(UINT32);
    header->w = 0;
    header->prdtl = 0;
    header->prdbc = 0;
    FisRegH2D *fis = (FisRegH2D *)table->cfis;
    fis->fis_type = 0x27;
    fis->c = 1;
    fis->command = 0xea; // FLUSH CACHE EXT
    gAhciPort->is = 0xffffffff;
    __asm__ volatile("" ::: "memory");
    gAhciPort->ci = 1;
    while (gAhciPort->ci & 1)
        if (gAhciPort->is & (1U << 30)) return FALSE;
    return !(gAhciPort->is & (1U << 30));
}

BOOLEAN DiskWriteSectors(unsigned disk, UINT64 Lba, UINT32 SectorCount, const VOID *Buffer) {
    // Write through. Even a failed command may have changed some sectors.
    DiskInvalidate(disk,Lba,SectorCount);
    if (disk >= DiskCount() || !Buffer || !SectorCount) return FALSE;
    if (disk < ideCount) {
        ideIndex = ideDevices[disk];
        return IdeWriteSectors(Lba, SectorCount, Buffer);
    }
    ahciIndex = disk - ideCount;
    return AhciWriteSectors(Lba, SectorCount, Buffer);
}

// Legacy IDE ATAPI uses its own device selection and 2048-byte blocks.
// Keep the FAT disk's sector size and controller selection unchanged.
static UINT16 cdPort;
static UINT8 cdSelect;

static BOOLEAN PacketReady(UINT16 port, BOOLEAN data) {
    for (unsigned i = 0; i < 4; ++i) (void)inb(port + 0x206);
    for (unsigned i = 0; i < 1000000; ++i) {
        UINT8 status = inb(port + 7);
        if (!status || status == 0xff) return FALSE;
        if (status & ATA_SR_BSY) continue;
        if (status & (ATA_SR_ERR | 0x20)) return FALSE;
        return !!(status & ATA_SR_DRQ) == data;
    }
    return FALSE;
}

static void SelectPacketDevice(void) {
    outb(cdPort + 6, cdSelect);
    for (unsigned i = 0; i < 4; ++i) (void)inb(cdPort + 0x206);
}

static unsigned packetWords;

unsigned DiskCdSlots(void) { return 4 + sataCdCount; }

BOOLEAN DiskSelectCd(unsigned index) {
    sataCd = -1;
    if (index >= 4) {
        if (index >= DiskCdSlots()) return FALSE;
        sataCd = MAX_DISKS - 1 - (index - 4);
        return TRUE;
    }
    cdPort = index < 2 ? 0x170 : ATA_PRIMARY_IO;
    cdSelect = (index & 1) ? 0xB0 : 0xA0;
    for (unsigned i = 0; i < ideCount; ++i)
        if (cdPort == IdePort(ideDevices[i]) && cdSelect == IdeSelect(ideDevices[i])) return FALSE;
    SelectPacketDevice();
    outb(cdPort + 7, 0xA1); // IDENTIFY PACKET DEVICE
    if (!PacketReady(cdPort, TRUE)) return FALSE;
    UINT16 config = inw(cdPort);
    for (unsigned i = 1; i < 256; ++i) (void)inw(cdPort);
    packetWords = (config & 1) ? 8 : 6;
    return ((config >> 8) & 31) == 5 && PacketReady(cdPort, FALSE);
}

BOOLEAN DiskReadCdBlock(UINT32 block, UINT8 *dest) {
    if (sataCd >= 0) return AhciReadCd(block, dest);
    SelectPacketDevice();
    outb(cdPort + 1, 0);
    outb(cdPort + 4, 0);
    outb(cdPort + 5, 8);
    outb(cdPort + 7, 0xA0); // PACKET
    if (!PacketReady(cdPort, TRUE) || (inb(cdPort + 2) & 3) != 1) return FALSE;
    UINT8 cmd[16] = {0x28, 0, block >> 24, block >> 16, block >> 8, block, 0, 0, 1};
    for (unsigned i = 0; i < packetWords; ++i)
        outw(cdPort, cmd[i*2] | (cmd[i*2+1] << 8));

    for (unsigned remaining = 2048; remaining;) {
        if (!PacketReady(cdPort, TRUE) || (inb(cdPort + 2) & 3) != 2) return FALSE;
        unsigned bytes = inb(cdPort + 4) | (inb(cdPort + 5) << 8);
        if (!bytes || bytes > remaining || (bytes & 1)) return FALSE;
        remaining -= bytes;
        for (unsigned i = 0; i < bytes; i += 2) {
            UINT16 word = inw(cdPort);
            *dest++ = word;
            *dest++ = word >> 8;
        }
    }
    return PacketReady(cdPort, FALSE);
}
