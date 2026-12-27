#ifndef DISK_CONTROLLER_H
#define DISK_CONTROLLER_H

#include <efi/efi.h>

#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

typedef enum _DiskBusType {
    DISK_BUS_NONE = 0,
    DISK_BUS_IDE_PIO,
    DISK_BUS_AHCI_SATA,
    DISK_BUS_VIRTIO_SCSI
} DiskBusType;

// Scans PCI buses for AHCI, IDE, or VirtIO-SCSI controllers and initializes the available drives
BOOLEAN DiskControllerInit(VOID);

// Returns the active controller type detected during DiskControllerInit()
DiskBusType DiskGetActiveBus(VOID);

unsigned DiskCount(void);
// Addressable sectors for installation. Returns FALSE for unsupported geometry.
BOOLEAN DiskIdentify(unsigned disk, UINT32 *sectors, char model[41], char serial[21]);
BOOLEAN DiskReadSectors(unsigned disk, UINT64 Lba, UINT32 SectorCount, VOID *Buffer);

BOOLEAN DiskFlush(unsigned disk);
BOOLEAN DiskWriteSectors(unsigned disk, UINT64 Lba, UINT32 SectorCount, const VOID *Buffer);


unsigned DiskCdSlots(void);
BOOLEAN DiskSelectCd(unsigned index);
BOOLEAN DiskReadCdBlock(UINT32 block, UINT8 *dest);
#endif // DISK_CONTROLLER_H
