#ifndef EFI64DOS_USER_H
#define EFI64DOS_USER_H
#include "vmm.h"
#include "os_api.h"

#define USER_IMAGE (USER_BASE + 0x400000)
typedef struct UserProcess UserProcess;
typedef struct {
    uint64_t root;
    uintptr_t kernelStack;
    UserProcess *process;
} ThreadSpace;
void UserBootNetwork(void);
int UserStartInit(void);
int UserStartShell(void);
int ShellCommand(char *line);
void UserTls(uint64_t *fs,uint64_t *gs);
void UserLoadTls(void);
void UserCpuInit(void);
void UserActivate(ThreadSpace space);
ThreadSpace ThreadBind(ThreadSpace space);
int ExecEdosProgram(const uint8_t *,size_t,char *const [],OsApi *,const char *path);
// Consumes the raw file buffer, including on failure.
int ExecEdosOwned(uint8_t *, size_t, char *const [], OsApi *, const char *path);
// Consumes both image and permissions, even on failure.
int UserRun(void *image, size_t size, uint8_t *permissions, size_t entry, size_t stack,
            const void *dynamic, size_t dynBytes,
            char *const argv[], OsApi *api, const char *path);
// True only for allocations made on behalf of a native syscall.
unsigned UserQuantum(void);
unsigned UserParallel(UserProcess *);
void UserSamplePeer(UserProcess *);
unsigned UserUid(void);
unsigned UserGid(void);
int UserAllocating(void);
void UserAllocationFailed(size_t requested);
int UserPresents(unsigned tty);
int UserForeground(void);
int UserConsoleRead(void);
int UserInterrupted(void);
int UserIsShell(void);
int IsDosExecutable(const char *path);
int RunDosArgv(int argc, char *const *argv, int programIndex);
int UserRaw(void);
void UserTimer(uint64_t *frame,const void *fx);
void UserException(uint64_t *frame,const void *fx,uint64_t address);
void UserFault(unsigned vector, uint64_t error, uint64_t rip, uint64_t address);
#endif
