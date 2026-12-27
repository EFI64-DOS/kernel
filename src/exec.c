#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "os_api.h"
#include "edos.h"
#include "font.h"
#include <keyboard.h>
#include <sys/errno.h>

extern int ExecEdosProgram(const uint8_t *, size_t, char *const [], OsApi *);
extern const OsFileApi NativeFiles;
extern const OsClockApi NativeClock;
extern OsFramebuffer ConsoleFramebuffer(void);

#pragma pack(push, 1)
typedef struct {
    uint16_t e_magic;
    uint8_t  pad[58];
    uint32_t e_lfanew;
} PeDosHdr;

typedef struct {
    uint32_t Signature;
    uint16_t Machine;
    uint16_t NumberOfSections;
    uint32_t TimeDateStamp;
    uint32_t PointerToSymbolTable;
    uint32_t NumberOfSymbols;
    uint16_t SizeOfOptionalHeader;
    uint16_t Characteristics;
} PeCoffHdr;

typedef struct {
    uint32_t VirtualAddress;
    uint32_t Size;
} PeDataDir;

typedef struct {
    uint16_t Magic;
    uint8_t  MajorLinkerVersion;
    uint8_t  MinorLinkerVersion;
    uint32_t SizeOfCode;
    uint32_t SizeOfInitializedData;
    uint32_t SizeOfUninitializedData;
    uint32_t AddressOfEntryPoint;
    uint32_t BaseOfCode;
    uint64_t ImageBase;
    uint32_t SectionAlignment;
    uint32_t FileAlignment;
    uint16_t MajorOperatingSystemVersion;
    uint16_t MinorOperatingSystemVersion;
    uint16_t MajorImageVersion;
    uint16_t MinorImageVersion;
    uint16_t MajorSubsystemVersion;
    uint16_t MinorSubsystemVersion;
    uint32_t Win32VersionValue;
    uint32_t SizeOfImage;
    uint32_t SizeOfHeaders;
    uint32_t CheckSum;
    uint16_t Subsystem;
    uint16_t DllCharacteristics;
    uint64_t SizeOfStackReserve;
    uint64_t SizeOfStackCommit;
    uint64_t SizeOfHeapReserve;
    uint64_t SizeOfHeapCommit;
    uint32_t LoaderFlags;
    uint32_t NumberOfRvaAndSizes;
    PeDataDir DataDirectory[16];
} PeOptHdr64;

typedef struct {
    char     Name[8];
    uint32_t VirtualSize;
    uint32_t VirtualAddress;
    uint32_t SizeOfRawData;
    uint32_t PointerToRawData;
    uint32_t PointerToRelocations;
    uint32_t PointerToLinenumbers;
    uint16_t NumberOfRelocations;
    uint16_t NumberOfLinenumbers;
    uint32_t Characteristics;
} PeSecHdr;

typedef struct {
    uint32_t VirtualAddress;
    uint32_t SizeOfBlock;
} PeRelocBlock;
#pragma pack(pop)

static int ApiLastError(void) {
    return errno;
}

static void ApiPrint(const char *str) {
    if (str) ConsoleWrite(str, strlen(str));
}

static char ApiGetChar(void) {
    return (char)KbdGetChar();
}

int ExecPeProgram(const char *path, char *const argv[]) {
    if (!path || !*path) {
        return -1;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        return -1;
    }

    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize < (long)sizeof(EdosExecHeader)) { fclose(f); return -1; }

    uint8_t *raw = (uint8_t *)malloc((size_t)fileSize);
    if (!raw) { fclose(f); return -1; }
    size_t bytes = fread(raw, 1, (size_t)fileSize, f);
    fclose(f);
    if (bytes != (size_t)fileSize) { free(raw); return -2; }
    OsApi api = {
        .Magic   = OS_API_MAGIC,
        .Print   = ApiPrint,
        .GetChar = ApiGetChar,
        .Malloc  = malloc,
        .Free    = free,
        .Spawn   = ExecPeProgram,
        .Files   = &NativeFiles,
        .Screen  = ConsoleFramebuffer(),
        .Clock   = &NativeClock,
        .LastError = ApiLastError,
        .PollKey = KbdPollEvent
    };

    if (((EdosExecHeader *)raw)->magic == EDOS_MAGIC) {
        int rc = ExecEdosProgram(raw, bytes, argv, &api);
        free(raw);
        return rc;
    }

    PeDosHdr *dos = (PeDosHdr *)raw;
    if (dos->e_magic != 0x5A4D) { free(raw); return -2; }

    PeCoffHdr *coff = (PeCoffHdr *)(raw + dos->e_lfanew);
    if (coff->Signature != 0x00004550 || coff->Machine != 0x8664) { free(raw); return -2; }

    PeOptHdr64 *opt = (PeOptHdr64 *)((uint8_t *)(coff + 1));
    if (opt->Magic != 0x020B) { free(raw); return -2; }

    // Allocate 4KB-aligned image buffer on the kernel heap (EfiLoaderData is executable!)
    uint8_t *allocRaw = (uint8_t *)malloc(opt->SizeOfImage + 0x1000);
    if (!allocRaw) { free(raw); return -3; }
    uint8_t *image = (uint8_t *)(((uintptr_t)allocRaw + 0xFFF) & ~(uintptr_t)0xFFF);
    memset(image, 0, opt->SizeOfImage);

    // Copy headers & sections
    memcpy(image, raw, opt->SizeOfHeaders);
    PeSecHdr *sec = (PeSecHdr *)((uint8_t *)opt + coff->SizeOfOptionalHeader);
    for (uint16_t i = 0; i < coff->NumberOfSections; i++) {
        if (sec[i].SizeOfRawData > 0) {
            memcpy(image + sec[i].VirtualAddress, raw + sec[i].PointerToRawData, sec[i].SizeOfRawData);
        }
    }

    // Apply .reloc base relocations
    int64_t delta = (int64_t)(uintptr_t)image - (int64_t)opt->ImageBase;
    if (delta != 0 && opt->NumberOfRvaAndSizes > 5) {
        PeDataDir relocDir = opt->DataDirectory[5];
        if (relocDir.VirtualAddress != 0 && relocDir.Size > 0) {
            uint8_t *ptr = image + relocDir.VirtualAddress;
            uint8_t *end = ptr + relocDir.Size;
            while (ptr < end) {
                PeRelocBlock *blk = (PeRelocBlock *)ptr;
                if (blk->SizeOfBlock == 0) break;
                size_t count = (blk->SizeOfBlock - sizeof(PeRelocBlock)) / sizeof(uint16_t);
                uint16_t *entries = (uint16_t *)(blk + 1);
                for (size_t j = 0; j < count; j++) {
                    if ((entries[j] >> 12) == 10) { // IMAGE_REL_BASED_DIR64
                        uint64_t *patch = (uint64_t *)(image + blk->VirtualAddress + (entries[j] & 0x0FFF));
                        *patch += delta;
                    }
                }
                ptr += blk->SizeOfBlock;
            }
        }
    }

    int argc = 0;
    if (argv) {
        while (argv[argc] != NULL) {
            argc++;
        }
    }

    AppEntryFn entry = (AppEntryFn)(uintptr_t)(image + opt->AddressOfEntryPoint);
    free(raw);
    KbdStream stream = {0};
    KbdStream *parent = KbdSwitchStream(&stream);
    int exitCode = entry(argc, argv, &api);
    ConsoleResetAnsi();
    KbdSwitchStream(parent);

    free(allocRaw);
    return exitCode;
}
