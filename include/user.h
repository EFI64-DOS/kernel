#ifndef EFI64DOS_USER_H
#define EFI64DOS_USER_H
#include "vmm.h"
#include "os_api.h"

#define USER_IMAGE (USER_BASE + 0x400000)
typedef struct UserProcess UserProcess;
typedef struct {
    uint64_t pml4_phys;
    uintptr_t rsp0;
    UserProcess *process;
} ThreadSpace;
int UserStartShell(void);
int ShellCommand(char *line);
void UserCpuInit(void);
void UserActivate(ThreadSpace space);
ThreadSpace ThreadBind(ThreadSpace space);
int ExecEdosProgram(const uint8_t *, size_t, char *const [], OsApi *, const char *path);
// Consumes both image and permissions, even on failure.
int UserRun(void *image, size_t size, uint8_t *permissions, size_t entry, size_t stack,
            char *const argv[], OsApi *api, const char *path);
// True only for allocations made on behalf of a native syscall.
unsigned UserUid(void);
unsigned UserGid(void);
int UserAllocating(void);
void UserAllocationFailed(size_t requested);
int UserForeground(void);
int UserConsoleRead(void);
int UserInterrupted(void);
int UserIsShell(void);
int UserRaw(void);
void UserTimer(uint64_t *frame);
void UserFault(unsigned vector, uint64_t error, uint64_t rip, uint64_t address);
#endif
