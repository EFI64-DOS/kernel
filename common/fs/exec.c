#include <asm/cpu.h>
#include "heap.h"
#include "fs.h"
#include "user.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "os_api.h"
#include "edos.h"
#include "elf64.h"
#include "font.h"
#include <keyboard.h>
#include <sys/errno.h>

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

static int loadProgram(const char *path, char *const argv[], unsigned depth);

int ExecPeProgram(const char *path, char *const argv[]) {
    return loadProgram(path,argv,0);
}

// Keep the argument vector on the heap. Each level can add an interpreter
// argument and a script path. The loader copies both before returning.
static int script(char *line, const char *path, char *const argv[], unsigned depth) {
    if (depth >= 4) { errno=ELOOP; return -1; }
    char *interpreter=line+strspn(line," \t");
    if (!*interpreter) return -2;
    char *arg=interpreter+strcspn(interpreter," \t");
    if (*arg) *arg++=0;
    arg+=strspn(arg," \t");
    char *end=arg+strlen(arg);
    while (end>arg && (end[-1]==' ' || end[-1]=='\t')) *--end=0;
    char **args=HeapTryAlloc(513*sizeof(*args));
    if (!args) return -3;
    unsigned n=0;
    args[n++]=interpreter;
    if (*arg) args[n++]=arg;
    args[n++]=(char *)path;
    if (argv && argv[0]) {
        for (unsigned i=1;argv[i];i++) {
            if (n==512) { free(args); return -4; }
            args[n++]=argv[i];
        }
    }
    args[n]=NULL;
    char exe[520];
    if (FsAccess(interpreter,1,0)==ENOENT && !strchr(strrchr(interpreter,'/') ?
        strrchr(interpreter,'/')+1 : interpreter,'.')) {
        snprintf(exe,sizeof exe,"%s.exe",interpreter);
        interpreter=exe;
    }
    int rc=loadProgram(interpreter,args,depth+1);
    int saved=errno;
    free(args);
    errno=saved;
    return rc;
}

static int loadProgram(const char *path, char *const argv[], unsigned depth) {
    if (!path || !*path) {
        return -1;
    }

    int err=FsAccess(path,1,0);
    if (err) { errno=err; return -1; }
    // The normal file backend caches a whole file per open. Read the
    // executable directly so it never needs two copies of the raw bytes.
    FsDirEntry file;
    if (!FsFindPath((const CHAR8 *)path,&file)) { errno=ENOENT; return -1; }
    if (file.IsDirectory) { errno=EISDIR; return -1; }
    size_t bytes=file.FileSize;
    if (bytes<2 || bytes>EDOS_MAX_IMAGE) return -2;
    uint8_t *raw=HeapTryAlloc(bytes);
    if (!raw) return -3;
    if (FsReadFile(&file,raw,bytes)!=bytes) { free(raw); return -2; }
    if (raw[0]=='#' && raw[1]=='!') {
        char line[512];
        size_t n=0;
        while (n+2<bytes && raw[n+2]!='\n' && raw[n+2]!='\r') {
            if (!raw[n+2] || n==sizeof line-1) { free(raw); return -2; }
            line[n]=raw[n+2];
            n++;
        }
        line[n]=0;
        free(raw);
        return script(line,path,argv,depth);
    }
    if (bytes<sizeof(EdosExecHeader)) { free(raw); return -2; }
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

    if (!memcmp(raw,"\177ELF",4))
        return elf64_load(raw,bytes,argv,&api,path);

    if (((EdosExecHeader *)raw)->magic == EDOS_MAGIC) {
        return ExecEdosOwned(raw,bytes,argv,&api,path);
    }

    int rc = -2;
    uint8_t *image = NULL, *perm = NULL;
    PeDosHdr *dos = (void *)raw;
    if (bytes < sizeof(*dos) || dos->e_magic != 0x5a4d || dos->e_lfanew > bytes - sizeof(PeCoffHdr))
        goto done;
    PeCoffHdr *coff = (void *)(raw + dos->e_lfanew);
    size_t offset = dos->e_lfanew + sizeof(*coff);
    if (coff->Signature != 0x4550 || coff->Machine != ARCH_PE_MACHINE ||
        coff->SizeOfOptionalHeader < sizeof(PeOptHdr64) || coff->SizeOfOptionalHeader > bytes - offset)
        goto done;
    PeOptHdr64 *opt = (void *)(raw + offset);
    offset += coff->SizeOfOptionalHeader;
    size_t size = opt->SizeOfImage;
    size_t stack = opt->SizeOfStackReserve ? opt->SizeOfStackReserve : 262144;
    if (opt->Magic != 0x20b || !size || size > EDOS_MAX_IMAGE || stack > EDOS_MAX_STACK || stack < 65536 ||
        opt->SizeOfHeaders > size || opt->SizeOfHeaders > bytes ||
        offset + coff->NumberOfSections * sizeof(PeSecHdr) > opt->SizeOfHeaders ||
        opt->AddressOfEntryPoint >= size || opt->NumberOfRvaAndSizes > 16)
        goto done;
    image = VmmAllocate(size);
    perm = HeapTryAlloc(PAGE_ROUND(size) / 4096);
    if (perm)
        memset(perm, 0, PAGE_ROUND(size) / 4096);
    if (!image || !perm) {
        rc = -3;
        goto done;
    }
    memcpy(image, raw, opt->SizeOfHeaders);
    memset(perm, 'R', PAGE_ROUND(opt->SizeOfHeaders) / 4096);
    PeSecHdr *sections = (void *)(raw + offset);
    for (unsigned i = 0; i < coff->NumberOfSections; ++i) {
        PeSecHdr *sec = sections + i;
        size_t va = sec->VirtualAddress, len = sec->SizeOfRawData;
        size_t span = sec->VirtualSize > len ? sec->VirtualSize : len;
        int x = !!(sec->Characteristics & 0x20000000);
        int w = !!(sec->Characteristics & 0x80000000);
        if ((x && w) || (va & 4095) || va > size || span > size - va || sec->PointerToRawData > bytes ||
            len > bytes - sec->PointerToRawData)
            goto done;
        for (size_t j = va; j < va + span; j += 4096) {
            if (perm[j / 4096])
                goto done;
            perm[j / 4096] = x ? 'X' : w ? 'W' : 'R';
        }
        memcpy(image + va, raw + sec->PointerToRawData, len);
    }
    if (USER_IMAGE != opt->ImageBase) {
        if (opt->NumberOfRvaAndSizes <= 5)
            goto done;
        PeDataDir dir = opt->DataDirectory[5];
        size_t pos = dir.VirtualAddress;
        if (!dir.Size || pos > size || dir.Size > size - pos)
            goto done;
        size_t end = pos + dir.Size;
        while (pos < end) {
            if (end - pos < sizeof(PeRelocBlock))
                goto done;
            PeRelocBlock block;
            memcpy(&block, image + pos, sizeof(block));
            if (block.SizeOfBlock < sizeof(block) || (block.SizeOfBlock & 1) || block.SizeOfBlock > end - pos)
                goto done;
            size_t next = pos + block.SizeOfBlock;
            for (pos += sizeof(block); pos < next; pos += 2) {
                uint16_t item;
                memcpy(&item, image + pos, 2);
                if (!(item >> 12))
                    continue;
                size_t site = (size_t)block.VirtualAddress + (item & 4095);
                if ((item >> 12) != 10 || site + 8 > size || (site < end && site + 8 > dir.VirtualAddress))
                    goto done;
                uint64_t value;
                memcpy(&value, image + site, 8);
                value += USER_IMAGE - opt->ImageBase;
                memcpy(image + site, &value, 8);
            }
        }
    }
    uint32_t entry=opt->AddressOfEntryPoint;
    free(raw);
    raw=NULL;
    rc = UserRun(image, size, perm, entry, stack, NULL, 0, argv, &api, path);
    image = perm = NULL; // ownership transferred to UserRun
done:
    free(perm);
    VmmFree(image);
    free(raw);
    return rc;
}
