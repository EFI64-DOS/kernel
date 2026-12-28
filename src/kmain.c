#include "ip_stack.h"
#include "proc.h"
#include "net.h"
#include "ntp.h"
#include "clock.h"
#include <stdlib.h>
#include "iso9660.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/_default_fcntl.h>
#include <unistd.h>

#include "bootinfo.h"
#include "disk_controller.h"
#include "emu2.h"
#include "font.h"
#include "fs.h"
#include "keyboard.h"
#include "os_api.h"
#include <serial.h>
#include "thread.h"

#include "installer.h"
#include "user.h"
#include <errno.h>
extern int RunDosProgram(int argc, char **argv);
extern const char *GetCurrentWorkingDir(void);
extern volatile BOOLEAN gInEmu2; // Expose from syscalls.c
extern int RunJavaClass(int argc, char **argv);

static void FatFlushThread(void *arg) {
    (void)arg;
    for (;;) {
        // Keep DHCP and receive processing alive even when no shell is
        // waiting for keyboard input. Never call lwIP inside an IRQ.
        static unsigned lastPoll;
        unsigned now=ClockUptimeMs();
        if (now-lastPoll>=10) {
            lastPoll=now;
            IpPoll();
            ProcNetworkPoll();
        }
        (void)FsFlushWrites();
        ThreadYield();
    }
}

// Parse one DOS path, preserving backslashes and spaces inside quotes.
static char *FileArg(char **line) {
    char *p = *line;
    while (*p == ' ' || *p == '\t') ++p;
    char *start = p;
    if (*p == '"') {
        start = ++p;
        while (*p && *p != '"') ++p;
        if (!*p) return NULL;
    } else while (*p && *p != ' ' && *p != '\t') ++p;
    if (*p) *p++ = 0;
    while (*p == ' ' || *p == '\t') ++p;
    *line = p;
    return *start ? start : NULL;
}

static BOOLEAN FileCommand(char *line) {
    size_t len = strcspn(line, " \t");
    static const char *const names[] = {"type", "copy", "mkdir", "del", "ren"};
    unsigned cmd = 0;
    while (cmd < sizeof names / sizeof names[0] &&
           (strlen(names[cmd]) != len || strncasecmp(names[cmd], line, len))) ++cmd;
    if (cmd == sizeof names / sizeof names[0]) return FALSE;
    char *args = line + len;
    char *src = FileArg(&args);
    BOOLEAN pair = cmd == 1 || cmd == 4;
    char *dst = pair ? FileArg(&args) : NULL;
    if (!src || (pair && !dst) || *args) {
        printf("Usage: %s path%s\n", names[cmd], pair ? " destination" : "");
        return TRUE;
    }
    FsDirEntry entry, target;
    BOOLEAN ok = FALSE;
    if (cmd == 2) {
        ok = !FsFindPath((CHAR8 *)src, &entry) && FsCreatePath((CHAR8 *)src, TRUE, NULL);
    } else if (!FsFindPath((CHAR8 *)src, &entry)) {
        printf("File not found\n");
        return TRUE;
    } else if (pair && FsFindPath((CHAR8 *)dst, &target)) {
        printf("Destination already exists\n");
        return TRUE;
    } else if (cmd == 4) {
        ok = FsRenamePath((CHAR8 *)src, (CHAR8 *)dst);
    } else if (!entry.IsDirectory && cmd == 3) {
        ok = !(entry.Attributes & 1) && FsDeletePath((CHAR8 *)src);
    } else if (!entry.IsDirectory) {
        UINT8 *buf = malloc((size_t)entry.FileSize + 1);
        if (buf && FsReadFile(&entry, buf, entry.FileSize) == entry.FileSize) {
            if (!dst) {
                buf[entry.FileSize] = 0;
                printf("%s\n", (char *)buf);
                ok = TRUE;
            } else if (FsCreatePath((CHAR8 *)dst, FALSE, &target)) {
                ok = FsWriteFile(&target, buf, entry.FileSize);
                if (!ok) FsDeletePath((CHAR8 *)dst);
            }
        }
        free(buf);
    }
    if (!ok || !FsFlushWrites()) printf("%s failed\n", names[cmd]);
    return TRUE;
}

static void CmdDir(const char *arg) {
    while (*arg == ' ' || *arg == '\t') arg++;

    const char *targetPath = (*arg != '\0') ? arg : GetCurrentWorkingDir();
    FsDirEntry entry;
    char full[256];
    if (!FsResolvePath(targetPath, full) || !FsFindPath((const CHAR8 *)full, &entry)) {
        printf("File Not Found\n");
        return;
    }
    if (!entry.IsDirectory) {
        printf("%-13s %10u  %s\n", entry.Name, entry.FileSize, entry.LongName);
        return;
    }
    FsDirEntry *entries = NULL;
    UINT32 count;
    for (UINT32 capacity = 64; ; capacity *= 2) {
        FsDirEntry *next = realloc(entries, capacity * sizeof(*entries));
        if (!next) { free(entries); printf("Out of memory\n"); return; }
        entries = next;
        count = FsListDir(&entry, entries, capacity);
        if (count < capacity) break;
    }
    printf(" Directory of %s\n\n", full);

    UINT32 fileCount = 0, dirCount = 0;
    UINT64 totalBytes = 0;

    for (UINT32 i = 0; i < count; i++) {
        if (entries[i].IsDirectory) {
            printf("%-13s    <DIR>      %s\n", entries[i].Name, entries[i].LongName);
            dirCount++;
        } else {
            printf("%-13s %10u  %s\n", entries[i].Name, entries[i].FileSize, entries[i].LongName);
            fileCount++;
            totalBytes += entries[i].FileSize;
        }
    }

    free(entries);
    printf("     %4u File(s)   %12llu bytes\n", fileCount, (unsigned long long)totalBytes);
    printf("     %4u Dir(s)\n", dirCount);
}

static int HasExtension(const char *path, const char *extension) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\' || *p == ':') base = p + 1;
    }
    const char *dot = NULL;
    for (const char *p = base; *p; p++) {
        if (*p == '.') dot = p;
    }
    if (!dot) return 0;
    while (*dot && *extension) {
        if (toupper((unsigned char)*dot++) != toupper((unsigned char)*extension++)) return 0;
    }
    return *dot == '\0' && *extension == '\0';
}

static int IsDosExecutable(const char *path) {
    if (HasExtension(path, ".COM")) return 1;
    if (!HasExtension(path, ".EXE")) return 0;

    FILE *file = fopen(path, "rb");
    if (!file) return 0;

    unsigned char header[64];
    size_t headerBytes = fread(header, 1, sizeof(header), file);
    if (headerBytes < 2 || header[0] != 'M' || header[1] != 'Z') {
        fclose(file);
        return 0;
    }

    int isPe = 0;
    if (headerBytes == sizeof(header)) {
        unsigned long peOffset = (unsigned long)header[0x3C] |
                                 ((unsigned long)header[0x3D] << 8) |
                                 ((unsigned long)header[0x3E] << 16) |
                                 ((unsigned long)header[0x3F] << 24);
        if (fseek(file, 0, SEEK_END) == 0) {
            long fileSize = ftell(file);
            if (fileSize >= 0 && peOffset >= sizeof(header) &&
                peOffset <= (unsigned long)fileSize &&
                (unsigned long)fileSize - peOffset >= 4 &&
                fseek(file, (long)peOffset, SEEK_SET) == 0) {
                unsigned char signature[4];
                isPe = fread(signature, 1, sizeof(signature), file) == sizeof(signature) &&
                       signature[0] == 'P' && signature[1] == 'E' &&
                       signature[2] == 0 && signature[3] == 0;
            }
        }
    }

    fclose(file);
    return !isPe; // MZ without a PE signature is a DOS executable.
}

static int ResolveExecutableName(const char *name, char *resolved, size_t capacity) {
    if (HasExtension(name, ".COM") || HasExtension(name, ".EXE")) return 0;

    static const char *extensions[] = { ".EXE", ".COM" };
    for (size_t i = 0; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
        int written = snprintf(resolved, capacity, "%s%s", name, extensions[i]);
        if (written < 0 || (size_t)written >= capacity) return 0;
        FILE *file = fopen(resolved, "rb");
        if (file) {
            fclose(file);
            return 1;
        }
    }
    return 0;
}

static int RunDosArgv(int argc, char **argv, int programIndex) {
    char *dosArgv[17];
    int dosArgc = 1;
    dosArgv[0] = "emu2";
    for (int i = programIndex; i < argc && dosArgc < 16; i++) {
        dosArgv[dosArgc++] = argv[i];
    }

    char fullDosProg[260];
    char *program = dosArgv[1];
    if (!FsResolvePath(program, fullDosProg)) return -1;
    dosArgv[1] = fullDosProg[0] == 'C' ? fullDosProg + 2 : fullDosProg;
    int rc;
    do {
        rc = RunDosProgram(dosArgc, dosArgv);
    } while (rc == EMU2_REBOOT);
    return rc;
}

// Snapshot the script before running it. Commands can change the current
// drive, launch other programs or replace the file while it is executing.
#define AUTOEXEC_LIMIT (32 * 1024)
static char autoexec[AUTOEXEC_LIMIT + 1];

static char *LoadAutoexec(void) {
    FsDirEntry entry;
    if (!FsFindPath((const CHAR8 *)"\\AUTOEXEC.BAT", &entry) || entry.IsDirectory ||
        !entry.FileSize) return NULL;
    if (entry.FileSize > AUTOEXEC_LIMIT) {
        printf("AUTOEXEC.BAT exceeds 32 KiB, skipping.\n");
        return NULL;
    }
    if (FsReadFile(&entry, autoexec, entry.FileSize) != entry.FileSize ||
        memchr(autoexec, 0, entry.FileSize)) {
        printf("Cannot read AUTOEXEC.BAT as text.\n");
        return NULL;
    }
    autoexec[entry.FileSize] = 0;
    char *eof = strchr(autoexec, 0x1a);
    if (eof) *eof = 0;
    return autoexec;
}

static BOOLEAN NextAutoexecLine(char **cursor, char line[BOOT_LINE_SIZE], BOOLEAN *echo) {
    while (*cursor && **cursor) {
        char *cmd = *cursor;
        char *end = cmd + strcspn(cmd, "\r\n");
        *cursor = *end ? end + 1 : end;
        while (end > cmd && (end[-1] == ' ' || end[-1] == '\t')) --end;
        *end = 0;
        while (*cmd == ' ' || *cmd == '\t') ++cmd;
        BOOLEAN quiet = *cmd == '@';
        if (quiet) ++cmd;
        while (*cmd == ' ' || *cmd == '\t') ++cmd;
        if (!*cmd || !strncmp(cmd, "::", 2) ||
            (!strncasecmp(cmd, "rem", 3) && (!cmd[3] || isspace((unsigned char)cmd[3]))))
            continue;
        if (strlen(cmd) >= BOOT_LINE_SIZE) {
            printf("AUTOEXEC.BAT: command too long, skipping line.\n");
            continue;
        }
        if (*echo && !quiet) printf("%s\n", cmd);
        if (!strcasecmp(cmd, "echo off") || !strcasecmp(cmd, "echo on")) {
            *echo = !strcasecmp(cmd, "echo on");
            continue;
        }
        strcpy(line, cmd);
        return TRUE;
    }
    return FALSE;
}

// DOS batch and boot-menu syntax is retained for startup commands.
static int runCommand(char *line, int service) {
    do {
        if (line[0] && line[1] == ':' && !line[2]) {
            if (chdir(line)) {
                printf("Invalid drive\n");
                return -1;
            }
        } else if (FileCommand(line)) {
            continue;
        } else if (!strcasecmp(line, "echo.")) {
            printf("\n");
        } else if (!strcasecmp(line, "cls")) {
            ConsoleClear();
        } else if (!strncasecmp(line, "echo", 4) && (!line[4] || line[4] == ' ' || line[4] == '\t')) {
            printf("%s\n", line[4] ? line + 5 : "");
        } else if (!strcasecmp(line, "ver")) {
            printf("EFI64-DOS Version 0.1 (x86_64 Native)\n");
        } else if (!strcasecmp(line, "dhcp")) {
            IpCommand(NULL);
        } else if (!strncasecmp(line, "dns ", 4)) {
            IpCommand(line + 4);
        } else if (!strcasecmp(line, "ntp") || !strncasecmp(line, "ntp ", 4)) {
            NtpCommand(line + (line[3] ? 4 : 3));
        } else if (!strcasecmp(line, "net") || !strncasecmp(line, "net ", 4)) {
            if (!strcasecmp(line, "net off") || !strcasecmp(line, "net test"))
                IpStop();
            NetCommand(line + (line[3] ? 4 : 3));
        } else if (!strcasecmp(line, "help")) {
            printf("Available commands: ver, help, net [test|off], dhcp, dns HOST, ntp [HOST [local [gateway]]], setup.exe, cls, echo, dir [path], type, copy, mkdir, del, ren, cd, C:, D:, dos, java, cpu [386|486], video [vga|voodoo3], bootc [rw]\n");
        } else if (!strncasecmp(line, "video", 5) && (!line[5] || line[5] == ' ')) {
            if (!strcasecmp(line, "video voodoo3")) v3_enabled = 1;
            else if (!strcasecmp(line, "video vga")) v3_enabled = 0;
            else if (line[5]) { printf("Usage: video [vga|voodoo3]\n"); continue; }
            printf("DOS video: %s\n", v3_enabled ? "3dfx Voodoo3 PCI, 16 MiB (2D/VBE)" : "VGA");
        } else if (!strcasecmp(line, "bootc") || !strcasecmp(line, "bootc rw")) {
            char *args[] = {"emu2", line[5] ? "@boot-c-rw" : "@boot-c", NULL};
            int rc;
            do {
                rc = RunDosProgram(2, args);
            } while (rc == EMU2_REBOOT);
            if (rc) printf("[Boot exited with code %d]\n", rc);
        } else if (!strncasecmp(line, "cpu", 3) && (!line[3] || line[3] == ' ')) {
            const char *model = line + 3;
            while (*model == ' ') ++model;
            if (!strcmp(model, "486")) Emu2SetCpu(EMU2_486SX);
            else if (!strcmp(model, "386")) Emu2SetCpu(EMU2_386);
            else if (*model) {
                printf("Usage: cpu [386|486]\n");
                continue;
            }
            printf("DOS CPU: %s\n", Emu2GetCpu() == EMU2_486SX ? "80486SX" : "80386");
        } else if (!strncasecmp(line, "dir", 3) && (!line[3] || line[3] == ' ')) {
            CmdDir(line + 3);
        } else if (!strcasecmp(line, "test")) {
            FILE *f = fopen("\\EFI\\BOOT\\KERNEL.EXE", "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);

                char magic[2] = {0};
                fread(magic, 1, 2, f);
                printf("fopen() OK: size=%ld bytes, magic=%c%c\n", sz, magic[0], magic[1]);
                fclose(f);
            }
        } else if (strncasecmp(line, "dos ", 4) == 0) {
            char *emuArgv[16];
            int emuArgc = 0;
            emuArgv[emuArgc++] = "emu2";

            char *p = line + 4;
            while (*p && emuArgc < 15) {
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '\0') break;
                emuArgv[emuArgc++] = p;
                while (*p && *p != ' ' && *p != '\t') p++;
                if (*p) *p++ = '\0';
            }
            emuArgv[emuArgc] = NULL;

            if (emuArgc > 1) {
                int rc = RunDosArgv(emuArgc, emuArgv, 1);
                (void)FsFlushWrites();
                printf("\n[DOS exited with code %d]\n", rc);
            } else {
                printf("Usage: dos <program.com> [args...]\n");
            }
        } else if ((strncasecmp(line, "cd ", 3) == 0) || strcasecmp(line, "cd\\") == 0 || strcasecmp(line, "cd..") == 0) {
            const char *target = (line[2] == ' ') ? (line + 3) : (line + 2);
            while (*target == ' ' || *target == '\t') target++;
            if (chdir(target) != 0) {
                printf("Invalid directory\n");
                return -1;
            }
        } else if (!strcasecmp(line, "pwd")) {
            printf("%s", GetCurrentWorkingDir());
            printf("\n");
        } else if (!strcasecmp(line, "exit")) {
            IpStop();
            NetShutdown();
            printf("Bye!");
            return 1;
        } else if (strncasecmp(line, "java", 4) == 0 && (line[4] == '\0' || line[4] == ' ' || line[4] == '\t')) {
            // Preserve DOS backslashes and allow quoted JAR names and arguments.
            char *jargv[BOOT_LINE_SIZE / 2 + 1];
            int jargc = 0;
            char *src = line, *dst = line;
            int quoted = 0;
            while (*src) {
                while (*src == ' ' || *src == '\t') ++src;
                if (!*src) break;
                jargv[jargc++] = dst;
                while (*src) {
                    char c = *src++;
                    if (c == '"') quoted = !quoted;
                    else if (!quoted && (c == ' ' || c == '\t')) break;
                    else *dst++ = c;
                }
                *dst++ = 0;
            }
            if (quoted) {
                printf("Unclosed quote in Java command\n");
                continue;
            }
            int status = RunJavaClass(jargc, jargv);
            if (status) printf("[Java exited with code %d]\n", status);
        } else if (line[0] != '\0') {
            if (service) { errno=EINVAL; return -1; }
            char *argv[16];
            int argc = 0;
            char *p = line;

            while (*p && argc < 15) {
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '\0') break;
                argv[argc++] = p;
                while (*p && *p != ' ' && *p != '\t') p++;
                if (*p) *p++ = '\0';
            }
            argv[argc] = NULL;

            if (argc > 0) {
                char resolvedExecutable[260];
                if (ResolveExecutableName(argv[0], resolvedExecutable,
                                          sizeof(resolvedExecutable))) {
                    argv[0] = resolvedExecutable;
                }

                if (IsDosExecutable(argv[0])) {
                    int rc = RunDosArgv(argc, argv, 0);
                    (void)FsFlushWrites();
                    printf("[DOS exited with code %d]\n", rc);
                    continue;
                }

                int rc = ExecPeProgram(argv[0], argv);
                if (rc == -1) {
                    printf("Bad command or file name\n");
                } else {
                    printf("[Program exited with code %d]\n", rc);
                }
            }
        }
    } while (0);
    return 0;
}

int ShellCommand(char *line) {
    static const char *const commands[] = {
        "net","ntp","dns","dhcp","ver","cls","dir","copy",
        "del","ren","mkdir","dos","java","video","cpu","bootc"
    };
    size_t n = strcspn(line," ");
    for (unsigned i=0; i<sizeof commands/sizeof *commands; ++i) {
        if (strlen(commands[i])==n && !memcmp(commands[i],line,n)) {
            return runCommand(line,1);
        }
    }
    errno=EINVAL;
    return -1;
}

static _Noreturn void shellPanic(const char *reason) {
    FsSerialPrintf("Kernel panic: /bin/sh.exe %s\n",reason);
    printf("\nKernel panic: /bin/sh.exe %s\n",reason);
    fflush(stdout);
    for (;;) __asm__ volatile("cli; hlt");
}

int KernelShell(const BootInfo *info) {
    SerialInit();
    ClockInit();
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    BOOLEAN cdBoot = info->BootDrivePartitionLba == BOOT_FROM_CDROM;
    BOOLEAN disks = DiskControllerInit();
    if (disks) printf("Storage initialized (Bus=%d)\n", DiskGetActiveBus());
    BOOLEAN cdMounted = IsoMount(cdBoot);
    BOOLEAN diskMounted = FsMount(cdBoot, info->Startup.volumeId);
    if (diskMounted) {
        for (unsigned i=0; i<FsFatCount(); ++i)
            printf("%c: %s volume mounted%s\n", 'C'+i, FsIsEfs(i+2) ? "EFS" : "FAT",
                   cdBoot && !i ? " (read-only)" : "");
    } else printf("WARNING: Failed to mount the system volume.\n");
    if (cdMounted)
        printf("%c: ISO9660 CD-ROM mounted (read-only)\n", 'C' + FsFatCount());

    ThreadInit();
    KbdStartWorker();
    if (diskMounted && ThreadCreate(FatFlushThread, NULL, 16384) < 0)
        printf("WARNING: FAT write-back thread unavailable.\n");

    IpBoot();
    printf("Welcome to EFI64-DOS!\n\n");

    FsDirEntry shell;
    if (!diskMounted || !FsFindPath((const CHAR8 *)"C:/bin/sh.exe",&shell) || shell.IsDirectory)
        shellPanic("not found");

    char line[BOOT_LINE_SIZE];
    BOOLEAN echo = TRUE;
    char *script = LoadAutoexec();
    while (NextAutoexecLine(&script,line,&echo)) {
        int rc=runCommand(line,0);
        if (rc>0) return 0;
        if (rc<0) break;
    }
    const BootCommands *startup=&info->Startup;
    for (unsigned i=0; startup->count<=BOOT_LINES && i<startup->count; ++i) {
        memcpy(line,startup->line[i],sizeof line);
        line[sizeof line-1]=0;
        // Disk installation is a boot-menu action, never a shell command.
        if (!strcasecmp(line, "install")) {
            RunInstaller(info->RuntimeServices != NULL);
            continue;
        }
        printf("%s\n",line);
        int rc=runCommand(line,0);
        if (rc>0) return 0;
        if (rc<0) break;
    }

    FsSerialPrintf("Starting /bin/sh.exe\n");
    int rc=UserStartShell();
    if (rc<0) shellPanic(rc==-1 ? "not found or unreadable" : "could not start");
    IpStop();
    NetShutdown();
    (void)FsFlushWrites();
    return rc;
}
